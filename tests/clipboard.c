// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>

#define ADDR(value) ((long)(uintptr_t)(value))

static long call(long number, long first, long second, long third, long fourth, long fifth)
{
    register long r10 __asm__("r10") = fourth;
    register long r8 __asm__("r8") = fifth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return number;
}

struct offer {
    uint32_t size, version, count, reserved;
    struct { uint32_t format, reserved; uint64_t data, bytes; } entries[8];
};

struct info {
    uint32_t size, version, count, reserved;
    uint64_t revision, window, control;
    struct { uint32_t format, reserved; uint64_t bytes; } entries[8];
};

static long clip(long op, long first, long second, long third, long fourth)
{
    return call(7492, op, first, second, third, fourth);
}

static long clip_gui(long op, long window, long first, long second, long third)
{
    return call(7493, op, window, first, second, third);
}

static long publish(int format, const void *data, long length)
{
    const struct offer value = {sizeof(value), 1, 1, 0, {{format, 0, ADDR(data), length}}};
    return clip(0, ADDR(&value), 0, 0, 0);
}

static volatile long delivered;

static void receive(long message, long id, long control)
{
    if (message == 19)
        delivered = control == 0 ? id : -1;
}

static int equal(const char *a, const char *b, unsigned length)
{
    for (unsigned i = 0; i < length; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int test_volume(long window)
{
    char out[64];
    struct info info;
    const struct {
        uint32_t size, version, count, mode, offset, bytes;
        char path[12];
    } files = {16, 1, 1, 1, 24, 11, "/user/item"};
    long revision = publish(3, &files, sizeof(files));
    if (revision <= 0 || clip(4, 0, ADDR(&info), 0, 0) ||
        info.revision != (uint64_t)revision || info.count != 1 || info.entries[0].format != 3)
        return 2;
    long move = clip_gui(1, window, 0, 0, 0);
    if (move <= 0 || clip(6, move, 0, 0, 0))
        return 3;
    long child = call(57, 0, 0, 0, 0, 0);
    if (!child) {
        long result = clip(3, move, 0, 0, 0);
        call(60, result == -116 ? 0 : 1, 0, 0, 0, 0);
    }
    int status;
    if (child < 0 || call(61, child, ADDR(&status), 0, 0, 0) != child || status)
        return 4;
    long latest = publish(1, "replacement", 11);
    if (latest <= revision || clip(5, revision, 0, 0, 0) != -116 ||
        clip(2, move, 3, ADDR(out), 2) != -28 ||
        clip(2, move, 3, ADDR(out), sizeof(out)) != sizeof(files) ||
        !equal(out + files.offset, files.path, files.bytes) ||
        clip(3, move, 1, 0, 0) || clip(4, 0, ADDR(&info), 0, 0) ||
        info.revision != (uint64_t)latest)
        return 5;

    long edit = call(7456, window, 10, 10, 200, ADDR("Aé"));
    struct { uint32_t size, version; uint64_t anchor, cursor; } selection = {24, 1, 3, 1};
    if (edit <= 0 || clip_gui(2, window, edit, ADDR(&selection), 1) ||
        clip_gui(1, window, edit, 0, 0) ||
        call(7457, edit, ADDR(out), 0, 0, 0) || !equal(out, "Areplacement", 13))
        return 6;
    if (clip_gui(3, window, edit, 1, 0) || clip_gui(1, window, edit, 0, 0) != -30 ||
        clip(5, latest, 0, 0, 0) || clip(4, 0, ADDR(&info), 0, 0) != -61)
        return 7;
    return 0;
}

static int test_host(long window, char mode)
{
    if (mode == 'o') {
        if (publish(1, "from XJ380", 10) <= 0)
            return 8;
        call(1, 1, ADDR("ready\n"), 6, 0, 0);
        for (int i = 0; i < 150; i++)
            call(7430, 20, 0, 0, 0, 0);
        return 0;
    }
    if (mode == 'd' && publish(1, "guest clip", 10) <= 0)
        return 9;
    if (clip_gui(1, window, 0, 0, 0) < 0)
        return 10;
    for (int i = 0; i < 150 && !delivered; i++)
        call(7430, 20, 0, 0, 0, 0);
    char out[10];
    if (delivered <= 0 || clip(2, delivered, 1, ADDR(out), sizeof(out)) != sizeof(out) ||
        !equal(out, mode == 'd' ? "guest clip" : "from host!", sizeof(out)))
        return 11;
    return 0;
}

void _start(int argc, char **argv)
{
    const struct {
        uint32_t width, height;
        uint64_t title;
        uint8_t flags;
    } window = {320, 160, ADDR("Clipboard test"), 0};
    long handle = 0;
    int status = 1;
    if (!call(7392, ADDR(&handle), ADDR(&window), 0, 0, 0) &&
        call(7405, handle, ADDR(receive), 0, 0, 0) == 1 &&
        !clip_gui(0, handle, 1, 7, 0))
        status = argc > 1 ? test_host(handle, argv[1][0]) : test_volume(handle);
    call(60, status, 0, 0, 0, 0);
    __builtin_unreachable();
}
