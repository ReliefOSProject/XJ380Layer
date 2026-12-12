// SPDX-License-Identifier: Apache-2.0
#include "elf.h"
#include "gui.h"

#include <errno.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "blink/endian.h"
#include "blink/machine.h"

enum { STACK_SIZE = 1024 * 1024 + 2 * XJ_PAGE, DESTRUCTOR_LIMIT = 10816 };
enum { THREAD_PAUSE_NS = 1000000, GUI_PAUSE_NS = 16000000, NS_PER_SECOND = 1000000000 };
// Keep virtual TIDs outside the host PID range and within the Linux futex TID bits.
enum { GUEST_TID_MAX = 0x3fffffff };

struct tls_destructor {
    uint64_t function, object;
    struct tls_destructor *next;
};

struct futex_wait {
    uint64_t address;
    uint32_t mask;
    bool private_key, timed;
    clockid_t clock;
    struct timespec deadline;
    int result;
};

struct guest_thread {
    struct Machine *cpu;
    uint64_t id, stack, tls_mapping, tls_bytes, function_stack;
    struct tls_destructor *destructors;
    size_t destructor_count;
    int64_t result;
    struct timespec wake_time;
    clockid_t wake_clock;
    struct futex_wait futex;
    bool sleeping, yielded;
    bool native, running, finished, canceled, joining;
};

static void discard_destructors(struct tls_destructor *first)
{
    while (first) {
        struct tls_destructor *next = first->next;
        free(first);
        first = next;
    }
}

static void release_thread(struct guest *guest, struct guest_thread *thread)
{
    if (thread->cpu) {
        guest_signals_discard(guest, thread->cpu);
        FreeMachine(thread->cpu);
    }
    if (thread->stack)
        guest_release(guest, thread->stack, STACK_SIZE);
    if (thread->tls_mapping)
        guest_release(guest, thread->tls_mapping, thread->tls_bytes);
    if (thread->function_stack)
        guest_release(guest, thread->function_stack, XJ_CALL_STACK_SIZE);
    discard_destructors(thread->destructors);
    free(thread);
}

void threads_close(struct guest *guest)
{
    guest->main_futex = NULL;
    for (size_t i = 0; i < XJ_THREAD_LIMIT; i++) {
        if (guest->threads[i]) {
            release_thread(guest, guest->threads[i]);
            guest->threads[i] = NULL;
        }
    }
    discard_destructors(guest->destructors);
    guest->destructors = NULL;
    guest->destructor_count = 0;
}

bool thread_resources(const struct guest *guest)
{
    for (size_t i = 0; i < XJ_THREAD_LIMIT; i++)
        if (guest->threads[i])
            return true;
    return false;
}

static size_t thread_slot(const struct guest *guest)
{
    size_t slot = 0;
    while (slot < XJ_THREAD_LIMIT && guest->threads[slot])
        slot++;
    return slot;
}

static int create_thread(struct guest *guest, uint64_t handle, uint64_t entry, uint64_t argument)
{
    if (!guest->rtld || !handle || !entry)
        return -EINVAL;
    uint64_t id;
    if (guest_read(guest, &id, handle, sizeof(id)) || guest_check(guest, handle, sizeof(id), PROT_WRITE) ||
        guest_check(guest, entry, 1, PROT_EXEC))
        return -EFAULT;
    if (id)
        return -EBUSY;

    size_t slot = thread_slot(guest);
    if (slot == XJ_THREAD_LIMIT)
        return -EAGAIN;
    struct guest_thread *thread = calloc(1, sizeof(*thread));
    if (!thread)
        return -ENOMEM;

    uint64_t fs = 0;
    int error = rtld_thread_pointer(guest, &thread->tls_mapping, &thread->tls_bytes, &fs);
    if (!error) {
        thread->stack = guest_alloc(guest, STACK_SIZE, PROT_NONE);
        if (!thread->stack)
            error = -ENOMEM;
    }
    if (!error && ProtectVirtual(guest->cpu->system, thread->stack + XJ_PAGE, STACK_SIZE - 2 * XJ_PAGE,
                                 PROT_READ | PROT_WRITE, false) < 0)
        error = -errno;
    uint64_t stack = thread->stack + STACK_SIZE - XJ_PAGE - 8;
    uint64_t return_address = rtld_thread_return(guest);
    if (!error)
        error = guest_write(guest, stack, &return_address, sizeof(return_address));
    if (!error) {
        thread->cpu = NewMachine(guest->cpu->system, guest->cpu);
        if (!thread->cpu)
            error = -ENOMEM;
    }
    id = ++guest->thread_serial;
    if (!error)
        error = guest_write(guest, handle, &id, sizeof(id));
    if (error) {
        release_thread(guest, thread);
        return error;
    }
    thread->id = id;
    thread->cpu->tid = GUEST_TID_MAX - (int)slot;
    thread->cpu->ip = entry;
    thread->cpu->fs.base = fs;
    Put64(thread->cpu->sp, stack);
    Put64(thread->cpu->bp, 0);
    Put64(thread->cpu->di, argument);
    guest->threads[slot] = thread;
    return 0;
}

static int clone_thread(struct guest *guest, const uint64_t a[6])
{
    const uint64_t shared = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD;
    const uint64_t supported = shared | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID |
                               CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    uint64_t flags = a[0], stack = a[1], parent_tid = a[2], child_tid = a[3], tls = a[4];
    bool write_child = (flags & CLONE_CHILD_SETTID) || ((flags & CLONE_CHILD_CLEARTID) && child_tid);
    if ((flags & supported) != flags || (flags & shared) != shared)
        return -ENOSYS;
    if ((flags & CLONE_SETTLS) && tls >= XJ_ADDRESS_LIMIT)
        return -EPERM;
    if (stack < 8 || stack >= XJ_ADDRESS_LIMIT || guest_check(guest, stack - 8, 8, PROT_WRITE) ||
        ((flags & CLONE_PARENT_SETTID) && guest_check(guest, parent_tid, sizeof(uint32_t), PROT_WRITE)) ||
        (write_child && guest_check(guest, child_tid, sizeof(uint32_t), PROT_WRITE)))
        return -EFAULT;

    size_t slot = thread_slot(guest);
    if (slot == XJ_THREAD_LIMIT)
        return -EAGAIN;
    struct guest_thread *thread = calloc(1, sizeof(*thread));
    if (!thread)
        return -ENOMEM;
    thread->cpu = NewMachine(guest->cpu->system, guest->cpu);
    if (!thread->cpu) {
        free(thread);
        return -ENOMEM;
    }
    uint32_t tid = GUEST_TID_MAX - (int)slot;
    thread->native = true;
    thread->cpu->tid = tid;
    if (flags & CLONE_SETTLS)
        thread->cpu->fs.base = tls;
    if (flags & CLONE_CHILD_CLEARTID)
        thread->cpu->ctid = child_tid;
    Put64(thread->cpu->ax, 0);
    Put64(thread->cpu->sp, stack);

    int error = 0;
    if (flags & CLONE_PARENT_SETTID)
        error = guest_write(guest, parent_tid, &tid, sizeof(tid));
    if (!error && (flags & CLONE_CHILD_SETTID))
        error = guest_write(guest, child_tid, &tid, sizeof(tid));
    if (error) {
        release_thread(guest, thread);
        return error;
    }
    guest->threads[slot] = thread;
    return tid;
}

static struct timespec remaining_time(struct timespec deadline, struct timespec now)
{
    if (deadline.tv_sec < now.tv_sec ||
        (deadline.tv_sec == now.tv_sec && deadline.tv_nsec <= now.tv_nsec))
        return (struct timespec){0};
    struct timespec left = {deadline.tv_sec - now.tv_sec, deadline.tv_nsec - now.tv_nsec};
    if (left.tv_nsec < 0) {
        left.tv_sec--;
        left.tv_nsec += NS_PER_SECOND;
    }
    return left;
}

static int futex_timeout(struct futex_wait *wait)
{
    if (!wait->timed)
        return -EINPROGRESS;
    struct timespec now;
    if (clock_gettime(wait->clock, &now) < 0)
        return -errno;
    struct timespec left = remaining_time(wait->deadline, now);
    return left.tv_sec || left.tv_nsec ? -EINPROGRESS : -ETIMEDOUT;
}

static bool futex_ready(struct guest *guest, struct futex_wait *wait, const struct Machine *cpu)
{
    if (wait->result == -EINPROGRESS) {
        if (guest_signals_interrupting(guest, cpu))
            wait->result = -EINTR;
        else
            wait->result = futex_timeout(wait);
    }
    return wait->result != -EINPROGRESS;
}

static bool futex_wake_one(struct futex_wait *wait, uint64_t address, uint32_t mask, bool private_key)
{
    if (!wait || wait->address != address || !(wait->mask & mask) ||
        wait->private_key != private_key || wait->result != -EINPROGRESS)
        return false;
    wait->result = futex_timeout(wait);
    if (wait->result != -EINPROGRESS)
        return false;
    wait->result = 0;
    return true;
}

static int futex_wake(struct guest *guest, uint64_t address, uint32_t mask, bool private_key, int count)
{
    if (!count)
        return 0;
    int woken = futex_wake_one(guest->main_futex, address, mask, private_key);
    for (size_t i = 0; i < XJ_THREAD_LIMIT && woken < count; i++) {
        struct guest_thread *thread = guest->threads[i];
        if (thread && futex_wake_one(&thread->futex, address, mask, private_key))
            woken++;
    }
    return woken;
}

static int futex_deadline(struct guest *guest, struct futex_wait *wait, uint64_t address, bool absolute)
{
    int64_t timeout[2];
    int error = guest_read(guest, timeout, address, sizeof(timeout));
    if (error)
        return error;
    if (timeout[0] < 0 || timeout[1] < 0 || timeout[1] >= NS_PER_SECOND)
        return -EINVAL;
    wait->deadline = (struct timespec){.tv_sec = timeout[0], .tv_nsec = timeout[1]};
    if (!absolute) {
        struct timespec now;
        if (clock_gettime(wait->clock, &now) < 0)
            return -errno;
        long nanos = wait->deadline.tv_nsec + now.tv_nsec;
        if (__builtin_add_overflow(wait->deadline.tv_sec, now.tv_sec, &wait->deadline.tv_sec) ||
            __builtin_add_overflow(wait->deadline.tv_sec, nanos / NS_PER_SECOND, &wait->deadline.tv_sec))
            wait->deadline = (struct timespec){.tv_sec = INT64_MAX, .tv_nsec = NS_PER_SECOND - 1};
        else
            wait->deadline.tv_nsec = nanos % NS_PER_SECOND;
    }
    wait->timed = true;
    return 0;
}

static int futex_wait(struct guest *guest, struct futex_wait wait, uint32_t expected,
                      uint64_t timeout, bool absolute)
{
    if (timeout) {
        int error = futex_deadline(guest, &wait, timeout, absolute);
        if (error)
            return error;
    }
    uint32_t value;
    int error = guest_read(guest, &value, wait.address, sizeof(value));
    if (error || value != expected)
        return error ? error : -EAGAIN;
    if (futex_ready(guest, &wait, guest->cpu))
        return wait.result;

    struct guest_thread *thread = guest->active_thread;
    struct futex_wait *pending = &wait;
    if (thread) {
        thread->futex = wait;
        if (!guest->call_depth)
            return 0;
        pending = &thread->futex;
    } else {
        guest->main_futex = &wait;
    }
    // A worker can wake the main thread while its syscall is still on the host stack.
    while (!futex_ready(guest, pending, guest->cpu)) {
        if (!threads_run(guest))
            nanosleep(&(struct timespec){.tv_nsec = THREAD_PAUSE_NS}, NULL);
    }
    if (!thread)
        guest->main_futex = NULL;
    pending->address = 0;
    return pending->result;
}

static int futex_call(struct guest *guest, const uint64_t a[6])
{
    uint32_t op = a[1];
    uint32_t command = op & FUTEX_CMD_MASK;
    bool is_wait = command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET;
    if (!is_wait && command != FUTEX_WAKE && command != FUTEX_WAKE_BITSET)
        return -ENOSYS;
    uint32_t mask = command == FUTEX_WAIT || command == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY : a[5];
    if (a[0] % sizeof(uint32_t) || !mask || (!is_wait && (int32_t)a[2] < 0))
        return -EINVAL;
    bool private_key = op & FUTEX_PRIVATE_FLAG;
    if (!is_wait) {
        if (guest_check(guest, a[0], sizeof(uint32_t), PROT_READ))
            return -EFAULT;
        return futex_wake(guest, a[0], mask, private_key, (int32_t)a[2]);
    }
    struct futex_wait wait = {
        .address = a[0], .mask = mask, .private_key = private_key, .result = -EINPROGRESS,
        .clock = command == FUTEX_WAIT_BITSET && (op & FUTEX_CLOCK_REALTIME) ?
            CLOCK_REALTIME : CLOCK_MONOTONIC,
    };
    return futex_wait(guest, wait, a[2], a[3], command == FUTEX_WAIT_BITSET);
}

int thread_sleep(struct guest *guest, clockid_t clock, int flags, struct timespec wait, uint64_t out,
                 bool pump_gui)
{
    struct guest_thread *thread = guest->active_thread;
    bool schedule = thread ? !guest->call_depth : pump_gui || thread_resources(guest);
    struct timespec left;
    int result;
    if (!schedule || (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME)) {
        result = clock_nanosleep(clock, flags, &wait, &left);
    } else {
        if (!flags && clock == CLOCK_REALTIME)
            clock = CLOCK_MONOTONIC;
        struct timespec now;
        if (clock_gettime(clock, &now) < 0)
            return -errno;
        if (!flags) {
            wait.tv_nsec += now.tv_nsec;
            if (__builtin_add_overflow(wait.tv_sec, now.tv_sec, &wait.tv_sec) ||
                __builtin_add_overflow(wait.tv_sec, wait.tv_nsec / NS_PER_SECOND, &wait.tv_sec))
                return -EOVERFLOW;
            wait.tv_nsec %= NS_PER_SECOND;
        }
        if (thread) {
            thread->wake_time = wait;
            thread->wake_clock = clock;
            thread->sleeping = true;
            return 0;
        }

        do {
            if (pump_gui)
                gui_poll(guest);
            threads_run(guest);
            if (clock_gettime(clock, &now) < 0)
                return -errno;
            left = remaining_time(wait, now);
            if (!left.tv_sec && !left.tv_nsec)
                return 0;
            struct timespec interval = left;
            long pause = thread_resources(guest) ? THREAD_PAUSE_NS : GUI_PAUSE_NS;
            if (interval.tv_sec || interval.tv_nsec > pause)
                interval = (struct timespec){.tv_nsec = pause};
            result = clock_nanosleep(CLOCK_MONOTONIC, 0, &interval, NULL);
        } while (!result);
        if (result == EINTR && clock_gettime(clock, &now) == 0)
            left = remaining_time(wait, now);
    }
    if (result == EINTR && out && !flags) {
        const int64_t remaining[] = {left.tv_sec, left.tv_nsec};
        int error = guest_write(guest, out, remaining, sizeof(remaining));
        if (error)
            return error;
    }
    return -result;
}

static void run_thread(struct guest *guest, struct guest_thread *thread)
{
    struct Machine *previous = guest->cpu;
    struct guest_thread *caller = guest->active_thread;
    uint64_t previous_stack = guest->function_stack;
    unsigned previous_depth = guest->call_depth;
    if (!caller)
        guest->main_cpu = previous;
    guest->active_thread = thread;
    guest->function_stack = thread->function_stack;
    guest->call_depth = 0;
    guest->cpu = g_machine = thread->cpu;
    thread->running = true;
    thread->yielded = false;
    thread->cpu->canhalt = true;
    int reason = sigsetjmp(thread->cpu->onhalt, 1);
    if (!reason) {
        guest_signals_poll(guest);
        for (unsigned i = 0; i < 4096 && !thread->sleeping && !thread->yielded && !thread->futex.address; i++)
            ExecuteInstruction(thread->cpu);
    }
    thread->cpu->canhalt = false;
    thread->running = false;
    thread->function_stack = guest->function_stack;
    guest->cpu = g_machine = previous;
    guest->function_stack = previous_stack;
    guest->call_depth = previous_depth;
    guest->active_thread = caller;
    if (!caller)
        guest->main_cpu = NULL;
    if (reason == 3)
        guest_exit(guest, guest->status);
}

struct Machine *thread_signal_target(struct guest *guest, int tid)
{
    if (tid == getpid())
        return guest->active_thread ? guest->main_cpu : guest->cpu;
    for (size_t i = 0; i < XJ_THREAD_LIMIT; i++) {
        struct guest_thread *thread = guest->threads[i];
        if (thread && !thread->finished && thread->cpu->tid == tid)
            return thread->cpu;
    }
    return NULL;
}

bool threads_run(struct guest *guest)
{
    bool ran = false;
    for (size_t i = 0; i < XJ_THREAD_LIMIT; i++) {
        struct guest_thread *thread = guest->threads[i];
        if (!thread || thread->running || thread->finished)
            continue;
        if (thread->futex.address) {
            if (!futex_ready(guest, &thread->futex, thread->cpu))
                continue;
            Put64(thread->cpu->ax, thread->futex.result);
            thread->futex.address = 0;
        }
        if (thread->sleeping) {
            struct timespec now;
            if (clock_gettime(thread->wake_clock, &now) == 0) {
                struct timespec left = remaining_time(thread->wake_time, now);
                if (left.tv_sec || left.tv_nsec)
                    continue;
            }
            thread->sleeping = false;
        }
        run_thread(guest, thread);
        ran = true;
        if (thread->native && thread->finished) {
            guest->threads[i] = NULL;
            release_thread(guest, thread);
        }
    }
    return ran;
}

static int join_thread(struct guest *guest, uint64_t handle, uint64_t result)
{
    uint64_t id;
    if (guest_read(guest, &id, handle, sizeof(id)) ||
        guest_check(guest, handle, sizeof(id), PROT_WRITE) ||
        (result && guest_check(guest, result, sizeof(int64_t), PROT_WRITE)))
        return -EFAULT;
    if (!id)
        return -EINVAL;
    size_t slot = 0;
    while (slot < XJ_THREAD_LIMIT && (!guest->threads[slot] || guest->threads[slot]->id != id))
        slot++;
    if (slot == XJ_THREAD_LIMIT)
        return -ESRCH;
    struct guest_thread *thread = guest->threads[slot];
    if (thread->running)
        return -EDEADLK;
    if (thread->joining)
        return -EBUSY;
    thread->joining = true;
    while (!thread->finished) {
        if (!threads_run(guest))
            nanosleep(&(struct timespec){.tv_nsec = THREAD_PAUSE_NS}, NULL);
    }
    int error = 0;
    if (result && !thread->canceled)
        error = guest_write(guest, result, &thread->result, sizeof(thread->result));
    if (!error)
        error = guest_write(guest, handle, &(uint64_t){0}, sizeof(id));
    if (error) {
        thread->joining = false;
        return error;
    }
    bool canceled = thread->canceled;
    guest->threads[slot] = NULL;
    release_thread(guest, thread);
    return canceled ? -ECANCELED : 0;
}

static void destructor_list(struct guest *guest, struct tls_destructor ***head, size_t **count)
{
    struct guest_thread *thread = guest->active_thread;
    *head = thread ? &thread->destructors : &guest->destructors;
    *count = thread ? &thread->destructor_count : &guest->destructor_count;
}

static int register_destructor(struct guest *guest, uint64_t function, uint64_t object)
{
    struct tls_destructor **head;
    size_t *count;
    destructor_list(guest, &head, &count);
    if (*count == DESTRUCTOR_LIMIT || guest_check(guest, function, 1, PROT_EXEC))
        return -1;
    struct tls_destructor *entry = malloc(sizeof(*entry));
    if (!entry)
        return -1;
    *entry = (struct tls_destructor){.function = function, .object = object, .next = *head};
    *head = entry;
    (*count)++;
    return 0;
}

void thread_destruct(struct guest *guest)
{
    struct tls_destructor **head;
    size_t *count;
    destructor_list(guest, &head, &count);
    while (*head) {
        struct tls_destructor entry = **head;
        free(*head);
        *head = entry.next;
        (*count)--;
        guest_call(guest, entry.function, (const uint64_t[6]){entry.object});
    }
}

static _Noreturn void exit_thread(struct guest *guest, int64_t result, bool canceled)
{
    struct guest_thread *thread = guest->active_thread;
    if (!canceled)
        thread_destruct(guest);
    uint64_t clear_tid = guest->cpu->ctid;
    if (clear_tid && !guest_write(guest, clear_tid, &(uint32_t){0}, sizeof(uint32_t)))
        futex_wake(guest, clear_tid, FUTEX_BITSET_MATCH_ANY, false, 1);
    thread->canceled = canceled;
    thread->result = result;
    thread->finished = true;
    siglongjmp(thread->cpu->onhalt, 1);
}

int64_t thread_call(struct guest *guest, uint64_t number, const uint64_t args[6])
{
    switch (number) {
    case 24:
        if (guest->active_thread)
            guest->active_thread->yielded = true;
        else
            threads_run(guest);
        return sched_yield() < 0 ? -errno : 0;
    case 56:
        return clone_thread(guest, args);
    case 186:
        return guest->active_thread ? guest->cpu->tid : getpid();
    case 202:
        return futex_call(guest, args);
    case 218:
        guest->cpu->ctid = args[0];
        return guest->active_thread ? guest->cpu->tid : getpid();
    case XJ_TLS_ADDRESS:
        return rtld_tls_address(guest, args[0]);
    case XJ_TLS_DESTRUCTOR:
        return guest->rtld ? register_destructor(guest, args[0], args[1]) : -1;
    case XJ_THREAD_CREATE:
        return create_thread(guest, args[0], args[1], args[2]);
    case XJ_THREAD_JOIN:
        return join_thread(guest, args[0], args[1]);
    case XJ_THREAD_RETURN:
        if (!guest->active_thread)
            return -EINVAL;
        exit_thread(guest, (int64_t)args[0], false);
    case 60:
        if (guest->active_thread)
            exit_thread(guest, 0, true);
        return XJ_UNHANDLED;
    default:
        return XJ_UNHANDLED;
    }
}
