// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <stdint.h>

static long call(long number, long first, long second, long third, long fourth, long fifth,
                 long sixth)
{
    register long r10 __asm__("r10") = fourth;
    register long r8 __asm__("r8") = fifth;
    register long r9 __asm__("r9") = sixth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
}

static long paint(long operation, long window, long surface, long height)
{
    return call(7494, operation, window, surface, height, 0, 0);
}

static long pixel(long window, int x, int y)
{
    uint8_t rgb[3];
    long result = call(7406, window, x, y, 1, 1, (long)rgb);
    return result ? result : ((long)rgb[0] << 16) | ((long)rgb[1] << 8) | rgb[2];
}

static int test_paint(void)
{
    const struct {
        uint32_t width, height;
        uint64_t title;
        uint8_t flags;
    } description = {64, 48, (uintptr_t)"Paint test", 0};
    long window;
    if (call(7392, (long)&window, (long)&description, 0, 0, 0, 0))
        return 1;

    const int background = 0x32a060;
    const int selection = 0xe25324;
    long surface = paint(0, window, description.width, description.height);
    if (surface <= 0 || call(7399, surface, 0, 0, 63, 47, background) ||
        paint(1, window, surface, 0))
        return 2;
    if (pixel(window, 3, 4) != background || pixel(window, 50, 40) != background)
        return 3;

    surface = paint(0, window, description.width, description.height);
    if (surface <= 0 || call(7399, surface, 2, 2, 7, 7, selection) ||
        pixel(window, 3, 4) != background || paint(1, window, surface, 0))
        return 4;
    if (pixel(window, 3, 4) != selection || pixel(window, 50, 40) != background)
        return 5;

    surface = paint(0, window, description.width, description.height);
    if (surface <= 0 || call(7399, surface, 2, 2, 7, 7, background) ||
        paint(2, window, surface, 0) || pixel(window, 3, 4) != selection)
        return 6;

    const char *picture = "/system/resources/image/fm_bg.png";
    uint32_t width, height;
    if (call(7440, (long)&width, (long)&height, (long)picture, 0, 0, 0) ||
        width != 1012 || height != 125)
        return 7;
    if (call(7404, window, 0, 0, width, height, (long)picture) ||
        pixel(window, 10, 10) != 0x1d4875)
        return 8;
    return 0;
}

static int test_fullscreen(void)
{
    struct {
        uint32_t width, height;
        uint64_t title;
        uint8_t flags;
    } description = {0, 0, (uintptr_t)"Fullscreen test", 0};
    long window;
    if (call(7392, (long)&window, (long)&description, 0, 0, 0, 0) != -EINVAL || window)
        return 9;
    description.flags = 2;
    if (call(7392, (long)&window, (long)&description, 0, 0, 0, 0) || !window)
        return 10;
    uint64_t width, height;
    if (call(7426, window, (long)&width, (long)&height, 0, 0, 0) || !width || !height)
        return 11;
    uint32_t screen_width, screen_height;
    if (call(7473, 0, 0, (long)&screen_width, (long)&screen_height, 0, 0) ||
        screen_width != width || screen_height != height)
        return 12;
    uint32_t pixel = 0x12345678;
    if (call(7473, (long)&pixel, 1, (long)&screen_width, (long)&screen_height, 0, 0) != -ENODEV ||
        pixel != 0x12345678 || call(7473, 0, 0, (long)&screen_width, 0, 0, 0) != -EFAULT)
        return 13;
    return 0;
}

void _start(void)
{
    int result = test_paint();
    call(60, result ? result : test_fullscreen(), 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
