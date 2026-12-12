// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <stdint.h>

static long call(long number, uint64_t first, uint64_t second, uint64_t third)
{
    __asm__ volatile("syscall" : "+a"(number) : "D"(first), "S"(second), "d"(third)
                     : "rcx", "r11", "memory");
    return number;
}

static volatile unsigned seen;

static void receive(uint64_t type, uint64_t high, uint64_t low)
{
    if (type == 21 && high == 1)
        seen |= 1;
    if ((type == 22 || type == 23) && high == 30)
        seen |= type == 22 ? 2 : 4;
    if (type == 24 && high == 81 && low == 73)
        seen |= 8;
    if (type == 26 && high == 0x110)
        seen |= low ? 16 : 32;
    if (type == 27 && high == 1)
        seen |= 64;
    if (type == 25)
        seen |= 128;
}

void _start(void)
{
    const struct {
        uint32_t width, height;
        const char *title;
        uint8_t flags;
    } desc = {240, 140, "XJ380 native input ABI", 0xb0};
    uint64_t window = 0;
    int status = 1;
    if (!call(7392, (uintptr_t)&window, (uintptr_t)&desc, 0) &&
        call(7510, window, 0, 0) == 2 && call(7510, 0, 7, 0) == 0 &&
        call(7510, window, 1, 0) == -EPERM &&
        call(7510, window, 2, 3) == -EINVAL &&
        call(7510, window, 8, 0) == -EOPNOTSUPP &&
        call(7511, 0, 0, 0) == 0 &&
        call(7405, window, (uintptr_t)receive, 0) == 1) {
        const int64_t delay[] = {0, 10000000};
        call(1, 1, (uintptr_t)"ready\n", 6);
        for (unsigned i = 0; i < 300 && seen != 255; i++)
            call(35, (uintptr_t)delay, 0, 0);
        status = seen == 255 ? 0 : 2;
    }
    call(60, status, 0, 0);
    __builtin_unreachable();
}
