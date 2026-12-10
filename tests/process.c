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
    if (equal(argv[1], "terminal")) {
        char input[8] = {0};
        unsigned short size[4];
        if (call(3801, 0, 0, 0, 0) != 1 ||
            call(16, 0, 0x5413, ADDRESS(size), 0) || size[0] != 25 || size[1] != 80 ||
            call(0, 0, ADDRESS(input), sizeof(input), 0) != 5 || !equal(input, "line\n"))
            return 17;
        return call(1, 1, ADDRESS("tty response\n"), 13, 0) == 13 ? 34 : 18;
    }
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

static int test_terminal(void)
{
    const char *path = "/user/process.elf";
    const char *args[] = {"custom argv0", "terminal", "", 0};
    const char *env[] = {"TEST=terminal", 0};
    if (call(128956723895689204, 0, 0, 0, 0))
        return 5;
    long pid = call(7520, ADDRESS(path), ADDRESS(args), ADDRESS(env), 0);
    if (pid <= 0 || !(call(128956723895689207, 0, 0, 0, 0) & 1) ||
        call(128956723895689205, ADDRESS("line\n"), 0, 0, 0))
        return 6;
    int status;
    char output[1024];
    if (call(61, pid, ADDRESS(&status), 0, 0) != pid || status != 34 << 8 ||
        call(128956723895689206, ADDRESS(output), 0, 0, 0) || !equal(output, "tty response\r\n"))
        return 7;
    return 0;
}

void _start(int argc, char **argv, char **env)
{
    int status = argc == 1 ? test_parent() :
        argc == 2 && equal(argv[1], "terminal") ? test_terminal() : test_child(argc, argv, env);
    call(60, status, 0, 0, 0);
    __builtin_unreachable();
}
