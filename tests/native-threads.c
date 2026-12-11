// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <sched.h>
#include <stdint.h>

static long call(long number, long first, long second)
{
    __asm__ volatile("syscall" : "+a"(number) : "D"(first), "S"(second) : "rcx", "r11", "memory");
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
static volatile uint32_t parent_tid, child_tid, exit_tid, result;
static volatile int set_exit_tid;

int thread_entry(void)
{
    uint64_t value;
    __asm__ volatile("mov %%fs:0,%0" : "=r"(value));
    long tid = call(186, 0, 0);
    if (tid != child_tid || tid != parent_tid || value != tls)
        return 1;
    if (set_exit_tid) {
        exit_tid = tid;
        if (call(218, (long)&exit_tid, 0) != tid)
            return 2;
    }
    const int64_t delay[2] = {0, 1000000};
    if (call(35, (long)delay, 0))
        return 3;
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
    const long main_tid = call(186, 0, 0);
    // More launches than the scheduler's thread limit also checks that raw threads are reaped.
    for (unsigned i = 0; i < 72 && !status; i++) {
        child_tid = exit_tid = UINT32_MAX;
        parent_tid = result = 0;
        set_exit_tid = i % 2;
        long tid = spawn_thread(flags, stack + sizeof(stack), &parent_tid, &child_tid, &tls);
        if (tid <= 0 || tid == main_tid || tid != parent_tid) {
            status = 2;
            break;
        }
        volatile uint32_t *cleared = set_exit_tid ? &exit_tid : &child_tid;
        while (*cleared) {
            if (call(7430, 1, 0)) {
                status = 3;
                break;
            }
        }
        if (!result || (set_exit_tid && child_tid != tid))
            status = 4;
    }
    call(60, status, 0);
    __builtin_unreachable();
}
