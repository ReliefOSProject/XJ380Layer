// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>

static long call(long number, long first, long second, long third, long fourth)
{
    register long r10 __asm__("r10") = fourth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10)
                     : "rcx", "r11", "memory");
    return number;
}

#define ADDRESS(value) ((long)(uintptr_t)(value))

static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int test_child(int argc, char **argv, char **env)
{
    if (argc != 3 || !equal(argv[0], "custom argv0") || *argv[2] || !env[0])
        return 10;
    if (equal(argv[1], "exec") && equal(env[0], "TEST=exec")) {
        char value;
        if (call(72, 4, 1, 0, 0) != -9)
            return 11;
        if (call(0, 3, ADDRESS(&value), 1, 0) == 1 && value == 'B')
            return 31;
    }
    if (equal(argv[1], "spawn") && equal(env[0], "TEST=spawn"))
        return 32;
    return 12;
}

static int test_parent(void)
{
    char path[] = "/user/process.elf";
    char *const exec_args[] = {"custom argv0", "exec", "", 0};
    char *const spawn_args[] = {"custom argv0", "spawn", "", 0};
    char *const exec_env[] = {"TEST=exec", 0};
    char *const spawn_env[] = {"TEST=spawn", 0};
    int status;
    char value;
    if (call(2, ADDRESS("/user/process-data"), 578, 0600, 0) != 3 ||
        call(1, 3, ADDRESS("ABC"), 3, 0) != 3 ||
        call(8, 3, 0, 0, 0) != 0 ||
        call(72, 3, 1030, 4, 0) != 4)
        return 1;

    long child = call(57, 0, 0, 0, 0);
    if (!child) {
        if (call(0, 3, ADDRESS(&value), 1, 0) != 1 || value != 'A')
            return 13;
        if (call(59, ADDRESS("/bin/sh"), 0, 0, 0) != -2)
            return 14;
        call(59, ADDRESS(path), ADDRESS(exec_args), ADDRESS(exec_env), 0);
        return 15;
    }
    if (child < 0 || call(61, child, ADDRESS(&status), 0, 0) != child || status != 31 << 8 ||
        call(0, 3, ADDRESS(&value), 1, 0) != 1 || value != 'C')
        return 2;
    child = call(7520, ADDRESS(path), ADDRESS(spawn_args), ADDRESS(spawn_env), 0);
    if (child <= 0 || call(61, child, ADDRESS(&status), 0, 0) != child || status != 32 << 8)
        return 3;

    child = call(58, 0, 0, 0, 0);
    if (!child) {
        if (call(8, 3, 1, 0, 0) != 1)
            return 16;
        return 33;
    }
    if (child < 0 || call(8, 3, 0, 1, 0) != 1 ||
        call(61, child, ADDRESS(&status), 0, 0) != child || status != 33 << 8)
        return 4;
    return 0;
}

void _start(int argc, char **argv, char **env)
{
    call(60, argc == 1 ? test_parent() : test_child(argc, argv, env), 0, 0, 0);
    __builtin_unreachable();
}
