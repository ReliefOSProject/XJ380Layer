// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>
#include <stddef.h>
#include <sys/resource.h>
#include <sys/wait.h>

static long call(long number, long first, long second, long third, long fourth)
{
    register long r10 __asm__("r10") = fourth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10)
                     : "rcx", "r11", "memory");
    return number;
}

static long wait_event(int selector, int id, siginfo_t *info, int flags, struct rusage *usage)
{
    register long fourth __asm__("r10") = flags;
    register struct rusage *fifth __asm__("r8") = usage;
    long number = 247;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(selector), "S"(id), "d"(info), "r"(fourth), "r"(fifth)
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
    if (equal(argv[1], "spawn") && equal(env[0], "TEST=spawn")) {
        char cwd[32];
        if (call(79, ADDRESS(cwd), sizeof(cwd), 0, 0) < 0)
            return 19;
        return equal(cwd, "/") ? 32 : equal(cwd, "/user") ? 35 : 20;
    }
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
    if (call(158, 0x1001, ADDRESS(path), 0, 0))
        return 25;
    if (call(2, ADDRESS("/user/process-data"), 578, 0600, 0) != 3 ||
        call(1, 3, ADDRESS("ABC"), 3, 0) != 3 ||
        call(8, 3, 0, 0, 0) != 0 ||
        call(72, 3, 1030, 4, 0) != 4)
        return 1;

    long child = call(57, 0, 0, 0, 0);
    if (!child) {
        uint64_t gs;
        if (call(158, 0x1004, ADDRESS(&gs), 0, 0) || gs != (uint64_t)path)
            return 26;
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
    child = call(7520, ADDRESS("user/process.elf"), ADDRESS(spawn_args), ADDRESS(spawn_env),
                 ADDRESS("user"));
    char cwd[32];
    if (child <= 0 || call(61, child, ADDRESS(&status), 0, 0) != child || status != 35 << 8 ||
        call(79, ADDRESS(cwd), sizeof(cwd), 0, 0) < 0 || !equal(cwd, "/") ||
        call(7520, ADDRESS(path), 0, 0, ADDRESS(path)) != -20 ||
        call(7520, ADDRESS(path), 0, 0, ADDRESS("/absent")) != -2)
        return 8;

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

static int test_waitid(void)
{
    siginfo_t info;
    struct rusage usage;
    if (call(98, RUSAGE_SELF, ADDRESS(&usage), 0, 0) || usage.ru_utime.tv_usec < 0 ||
        call(98, RUSAGE_SELF, 1, 0, 0) != -14 ||
        wait_event(P_ALL, 0, &info, WEXITED | WNOHANG, 0) != -10)
        return 21;
    long priority = call(140, PRIO_PROCESS, 0, 0, 0);
    if (priority < 1 || priority > 40 || call(141, PRIO_PROCESS, 0, 20 - priority, 0) ||
        call(140, PRIO_PROCESS, 1, 0, 0) != -3)
        return 22;
    int child = (int)call(57, 0, 0, 0, 0);
    if (!child)
        return 36;
    if (child < 0 || wait_event(P_PID, child, (void *)1, WEXITED, 0) != -14 ||
        wait_event(P_PID, child, &info, WEXITED | WNOWAIT, &usage) ||
        info.si_pid != child || info.si_code != CLD_EXITED || info.si_status != 36 || info.si_uid)
        return 23;
    if (wait_event(P_ALL, 0, &info, WEXITED, 0) || info.si_pid != child ||
        wait_event(P_PID, child, &info, WEXITED | WNOHANG, 0) != -10)
        return 24;
    return 0;
}

static int spawn_and_wait(long number, const char *mode, char *const env[])
{
    const char *args[] = {"/user/process.elf", mode, 0};
    long pid = call(number, ADDRESS(args[0]), ADDRESS(args), ADDRESS(env), 0);
    int status;
    return pid > 0 && call(61, pid, ADDRESS(&status), 0, 0) == pid && status == 0;
}

static int test_environment(char **env)
{
    static const char expected[] =
        "PATH=/apps:/system/bin\0HOME=/user\0LAYER=account\0LITERAL=$(true) # UTF-8\0EMPTY=\0";
    char packed[sizeof(expected)];
    size_t size = sizeof(expected);
    if (call(7521, 0, 0, 0, 0) != (long)size ||
        call(7521, ADDRESS(packed), size - 1, 0, 0) != -34 ||
        call(7521, ADDRESS(packed), size, 0, 0) != (long)size)
        return 40;
    for (size_t i = 0; i < size; i++)
        if (packed[i] != expected[i])
            return 41;
    if (!env[2] || !equal(env[2], "LAYER=command"))
        return 42;
    char *const empty[] = {0};
    if (!spawn_and_wait(7451, "account-env", 0) ||
        !spawn_and_wait(7520, "account-env", 0) ||
        !spawn_and_wait(7499, "inherited-env", 0) ||
        !spawn_and_wait(7520, "empty-env", empty))
        return 43;
    long fd = call(2, ADDRESS("/users/guest/user.env"), 513, 0, 0);
    if (fd < 0 || call(1, fd, ADDRESS("LAYER='"), 7, 0) != 7 ||
        call(3, fd, 0, 0, 0) ||
        call(7521, 0, 0, 1, 0) != -22 ||
        call(7521, ADDRESS(packed), size, 0, 0) != (long)size)
        return 44;
    for (size_t i = 0; i < size; i++)
        if (packed[i] != expected[i])
            return 45;
    return 0;
}

void _start(int argc, char **argv, char **env)
{
    int status;
    uint64_t gs = 1;
    if (call(158, 0x1004, ADDRESS(&gs), 0, 0) || gs)
        status = 27;
    else if (argc == 1)
        status = test_parent();
    else if (argc == 2 && equal(argv[1], "terminal"))
        status = test_terminal();
    else if (argc == 2 && equal(argv[1], "waitid"))
        status = test_waitid();
    else if (argc == 2 && equal(argv[1], "environment"))
        status = test_environment(env);
    else if (argc == 2 && equal(argv[1], "account-env"))
        status = !env[2] || !equal(env[2], "LAYER=account");
    else if (argc == 2 && equal(argv[1], "inherited-env"))
        status = !env[2] || !equal(env[2], "LAYER=command");
    else if (argc == 2 && equal(argv[1], "empty-env"))
        status = !!env[0];
    else if (argc == 3 && equal(argv[1], "language"))
        status = call(128956723895689214, 0, 0, 0, 0) != argv[2][0] - '0';
    else
        status = test_child(argc, argv, env);
    call(60, status, 0, 0, 0);
    __builtin_unreachable();
}
