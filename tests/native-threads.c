// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <linux/futex.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <asm/prctl.h>

static long call(long number, long first, long second)
{
    __asm__ volatile("syscall" : "+a"(number) : "D"(first), "S"(second) : "rcx", "r11", "memory");
    return number;
}

static long signal_call(long number, long first, long second, long third, long fourth)
{
    register long r10 __asm__("r10") = fourth;
    __asm__ volatile("syscall" : "+a"(number) : "D"(first), "S"(second), "d"(third), "r"(r10)
                     : "rcx", "r11", "memory");
    return number;
}

static long futex(volatile uint32_t *address, int op, uint32_t value, const int64_t *timeout, uint32_t mask)
{
    register const int64_t *argument4 __asm__("r10") = timeout;
    register long argument5 __asm__("r8") = 0;
    register uint64_t argument6 __asm__("r9") = mask;
    long number = 202;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(address), "S"(op), "d"(value), "r"(argument4), "r"(argument5), "r"(argument6)
                     : "rcx", "r11", "memory");
    return number;
}

long spawn_thread(unsigned flags, void *stack, volatile uint32_t *parent, volatile uint32_t *child,
                  const uint64_t *tls);

__asm__(
    ".text\n"
    ".global spawn_thread\n"
    "spawn_thread:\n"
    "mov %rcx, %r10\n"
    "mov $56, %eax\n"
    "syscall\n"
    "test %rax, %rax\n"
    "je 1f\n"
    "ret\n"
    "1: call thread_entry\n"
    "mov %eax, %edi\n"
    "mov $60, %eax\n"
    "syscall\n"
    "ud2\n");

static _Alignas(16) char stack[16384];
static const uint64_t tls = UINT64_C(0x123456789abcdef0);
static volatile uint32_t parent_tid, child_tid, exit_tid, result, gate, waiting;
static volatile int set_exit_tid;
static long main_tid;
static int queue_signal;
static const uint64_t gs_data = UINT64_C(0x2718281828459045);

int thread_entry(void)
{
    uint64_t value;
    __asm__ volatile("mov %%fs:0,%0" : "=r"(value));
    long tid = call(186, 0, 0);
    if (tid != child_tid || tid != parent_tid || value != tls)
        return 1;
    __asm__ volatile("mov %%gs:0,%0" : "=r"(value));
    if (value != gs_data || call(158, ARCH_SET_GS, 0))
        return 6;
    if (queue_signal) {
        siginfo_t info = {.si_signo = SIGUSR1, .si_code = SI_QUEUE};
        result = signal_call(297, main_tid, main_tid, SIGUSR1, (long)&info) == 0;
        return 0;
    }
    if (set_exit_tid) {
        exit_tid = tid;
        if (call(218, (long)&exit_tid, 0) != tid)
            return 2;
    }
    waiting = 1;
    if (futex(&gate, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 0, 0, 2) || gate != 1)
        return 3;
    const int64_t delay[2] = {0, 1000000};
    if (call(35, (long)delay, 0))
        return 4;
    result = 1;
    return 0;
}

void _start(void)
{
    const unsigned shared = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD;
    const unsigned flags = shared | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
                           CLONE_CHILD_CLEARTID;
    int status = 0;
    if (spawn_thread(flags, stack + sizeof(stack), &parent_tid, 0, &tls) != -EFAULT)
        status = 1;
    const int64_t expired[2] = {0, 0};
    const int64_t timeout[2] = {1, 0};
    if (futex(&gate, FUTEX_WAIT, 1, 0, 0) != -EAGAIN ||
        futex(&gate, FUTEX_WAIT, 0, expired, 0) != -ETIMEDOUT ||
        futex(&gate, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME, 0, expired, 2) != -ETIMEDOUT ||
        futex(&gate, FUTEX_WAIT_BITSET, 0, 0, 0) != -EINVAL ||
        futex(0, FUTEX_WAKE, 1, 0, 0) != -EFAULT)
        status = 2;
    main_tid = call(186, 0, 0);
    if (call(158, ARCH_SET_GS, (long)&gs_data))
        status = 6;
    // More launches than the scheduler's thread limit also checks that raw threads are reaped.
    for (unsigned i = 0; i < 72 && !status; i++) {
        child_tid = exit_tid = UINT32_MAX;
        parent_tid = result = gate = waiting = 0;
        set_exit_tid = i % 2;
        long tid = spawn_thread(flags, stack + sizeof(stack), &parent_tid, &child_tid, &tls);
        if (tid <= 0 || tid == main_tid || tid != parent_tid) {
            status = 3;
            break;
        }
        while (!waiting)
            call(24, 0, 0);
        gate = 1;
        if (futex(&gate, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1, 0, 1) ||
            futex(&gate, FUTEX_WAKE, 1, 0, 0) ||
            futex(&gate, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1, 0, 2) != 1) {
            status = 4;
            break;
        }
        volatile uint32_t *cleared = set_exit_tid ? &exit_tid : &child_tid;
        if (futex(cleared, FUTEX_WAIT, (uint32_t)tid, timeout, 0) ||
            *cleared || !result || (set_exit_tid && child_tid != tid))
            status = 5;
    }
    uint64_t base = 0;
    if (call(158, ARCH_GET_GS, (long)&base) || base != (uint64_t)&gs_data)
        status = 7;
    if (!status) {
        uint64_t mask = UINT64_C(1) << SIGUSR1;
        const struct timespec limit = {1, 0}, immediate = {0};
        siginfo_t info;
        result = 0;
        queue_signal = 1;
        if (signal_call(14, 0, (long)&mask, 0, sizeof(mask)))
            status = 8;
        long tid = spawn_thread(flags, stack + sizeof(stack), &parent_tid, &child_tid, &tls);
        if (!status && (tid <= 0 || signal_call(128, (long)&mask, (long)&info, (long)&limit, 8) != SIGUSR1 ||
                        !result || info.si_signo != SIGUSR1 ||
                        signal_call(128, (long)&mask, 0, (long)&immediate, 8) != -EAGAIN ||
                        signal_call(234, main_tid, tid, SIGUSR1, 0) != -ESRCH))
            status = 9;
    }
    call(60, status, 0);
    __builtin_unreachable();
}
