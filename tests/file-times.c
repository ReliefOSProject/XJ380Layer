// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>

static long call(long number, long first, long second, long third, long fourth)
{
    register long r10 __asm__("r10") = fourth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10)
                     : "rcx", "r11", "memory");
    return number;
}

#define ADDRESS(value) ((long)(uintptr_t)(value))

static int check_times(int read_only)
{
    static const char path[] = "/user/file-times";
    static const struct timespec initial[] = {{-123456789, 567890123}, {2200000000, 123456789}};
    long fd = call(2, ADDRESS(path), read_only ? O_RDONLY : O_CREAT | O_WRONLY, 0600, 0);
    if (fd < 0)
        return 1;
    if (!read_only && call(280, fd, 0, ADDRESS(initial), 0))
        return 2;
    struct stat st;
    if (call(5, fd, ADDRESS(&st), 0, 0) ||
        st.st_atim.tv_sec != initial[0].tv_sec || st.st_atim.tv_nsec != initial[0].tv_nsec ||
        st.st_mtim.tv_sec != initial[1].tv_sec || st.st_mtim.tv_nsec != initial[1].tv_nsec)
        return 3;
    if (!read_only)
        return 0;

    struct timespec new_times[] = {{0, UTIME_OMIT}, {0, 1000000000}};
    if (call(280, AT_FDCWD, ADDRESS(path), ADDRESS(new_times), 0) != -EINVAL)
        return 4;
    new_times[1] = (struct timespec){0, UTIME_NOW};
    if (call(280, fd, ADDRESS(""), ADDRESS(new_times), AT_EMPTY_PATH) ||
        call(4, ADDRESS(path), ADDRESS(&st), 0, 0) ||
        st.st_atim.tv_sec != initial[0].tv_sec || st.st_atim.tv_nsec != initial[0].tv_nsec ||
        st.st_mtim.tv_sec == initial[1].tv_sec || st.st_mtim.tv_sec != st.st_ctim.tv_sec ||
        st.st_mtim.tv_nsec != st.st_ctim.tv_nsec)
        return 5;
    return 0;
}

void _start(int argc)
{
    call(60, check_times(argc == 2), 0, 0, 0);
    __builtin_unreachable();
}
