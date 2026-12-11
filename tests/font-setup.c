// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>

static long syscall6(long number, long first, long second, long third, long fourth,
                     long fifth, long sixth)
{
    register long r10 __asm__("r10") = fourth;
    register long r8 __asm__("r8") = fifth;
    register long r9 __asm__("r9") = sixth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
}

__attribute__((force_align_arg_pointer))
void _start(void)
{
    long result = syscall6(83, (uintptr_t)"/system/resources/font", 0755, 0, 0, 0, 0);
    syscall6(60, result == 0 || result == -17 ? 0 : 1, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
