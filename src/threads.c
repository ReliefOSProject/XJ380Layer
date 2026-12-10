// SPDX-License-Identifier: Apache-2.0
#include "elf.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "blink/endian.h"
#include "blink/machine.h"

enum { STACK_SIZE = 1024 * 1024 + 2 * XJ_PAGE, DESTRUCTOR_LIMIT = 10816 };

struct tls_destructor {
    uint64_t function, object;
    struct tls_destructor *next;
};

struct guest_thread {
    struct Machine *cpu;
    uint64_t id, stack, tls_mapping, tls_bytes, function_stack;
    struct tls_destructor *destructors;
    size_t destructor_count;
    int64_t result;
    bool running, finished, canceled, joining;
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

    size_t slot = 0;
    while (slot < XJ_THREAD_LIMIT && guest->threads[slot])
        slot++;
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
    thread->cpu->ip = entry;
    thread->cpu->fs.base = fs;
    Put64(thread->cpu->sp, stack);
    Put64(thread->cpu->bp, 0);
    Put64(thread->cpu->di, argument);
    guest->threads[slot] = thread;
    return 0;
}

static void run_thread(struct guest *guest, struct guest_thread *thread)
{
    struct Machine *previous = guest->cpu;
    struct guest_thread *caller = guest->active_thread;
    uint64_t previous_stack = guest->function_stack;
    unsigned previous_depth = guest->call_depth;
    guest->active_thread = thread;
    guest->function_stack = thread->function_stack;
    guest->call_depth = 0;
    guest->cpu = g_machine = thread->cpu;
    thread->running = true;
    thread->cpu->canhalt = true;
    int reason = sigsetjmp(thread->cpu->onhalt, 1);
    if (!reason) {
        guest_signals_poll(guest);
        for (unsigned i = 0; i < 4096; i++)
            ExecuteInstruction(thread->cpu);
    }
    thread->cpu->canhalt = false;
    thread->running = false;
    thread->function_stack = guest->function_stack;
    guest->cpu = g_machine = previous;
    guest->function_stack = previous_stack;
    guest->call_depth = previous_depth;
    guest->active_thread = caller;
    if (reason == 3)
        guest_exit(guest, guest->status);
}

void threads_run(struct guest *guest)
{
    for (size_t i = 0; i < XJ_THREAD_LIMIT; i++) {
        struct guest_thread *thread = guest->threads[i];
        if (thread && !thread->running && !thread->finished)
            run_thread(guest, thread);
    }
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
    while (!thread->finished)
        threads_run(guest);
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
    thread->canceled = canceled;
    thread->result = result;
    thread->finished = true;
    siglongjmp(thread->cpu->onhalt, 1);
}

int64_t thread_call(struct guest *guest, uint64_t number, const uint64_t args[6])
{
    switch (number) {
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
