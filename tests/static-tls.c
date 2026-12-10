// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>

static _Thread_local volatile unsigned initialized __attribute__((aligned(64))) = 42;
static _Thread_local volatile unsigned zeroed[33];

void _start(void)
{
    int status = 0;
    if (initialized != 42 || (uintptr_t)&initialized % 64)
        status = 1;
    for (unsigned i = 0; i < 33; i++)
        if (zeroed[i])
            status = 2;
    zeroed[32] = ++initialized;
    if (zeroed[32] != 43)
        status = 3;
    __asm__ volatile("syscall" : : "a"(60), "D"(status) : "rcx", "r11", "memory");
    __builtin_unreachable();
}
