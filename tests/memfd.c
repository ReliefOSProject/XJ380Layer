// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>

static long call(long number, long first, long second, long third, long fourth, long fifth, long sixth)
{
    register long r10 __asm__("r10") = fourth;
    register long r8 __asm__("r8") = fifth;
    register long r9 __asm__("r9") = sixth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
}

#define ADDRESS(p) ((long)(uintptr_t)(p))

static int check_mapping(void)
{
    long fd = call(319, ADDRESS("shared buffer"), MFD_CLOEXEC | MFD_ALLOW_SEALING, 0, 0, 0, 0);
    if (fd < 0 || call(72, fd, F_GETFD, 0, 0, 0, 0) != FD_CLOEXEC ||
        call(77, fd, 4096, 0, 0, 0, 0))
        return 1;
    long shared = call(9, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shared <= 0)
        return 2;
    volatile char *bytes = (void *)(uintptr_t)shared;
    bytes[7] = 'G';
    char byte = 0;
    if (call(26, shared, 4096, MS_SYNC, 0, 0, 0) ||
        call(17, fd, ADDRESS(&byte), 1, 7, 0, 0) != 1 || byte != 'G' ||
        call(26, shared, 8192, MS_SYNC, 0, 0, 0) != -ENOMEM ||
        call(26, shared, 4096, MS_SYNC | MS_ASYNC, 0, 0, 0) != -EINVAL)
        return 3;
    if (call(11, shared, 4096, 0, 0, 0, 0) ||
        call(72, fd, F_ADD_SEALS, F_SEAL_WRITE, 0, 0, 0) ||
        call(9, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) != -EPERM)
        return 4;
    shared = call(9, 0, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (shared <= 0 || call(3, fd, 0, 0, 0, 0, 0))
        return 5;
    bytes = (void *)(uintptr_t)shared;
    return bytes[7] != 'G' || call(11, shared, 4096, 0, 0, 0, 0) ? 6 : 0;
}

static int check_preallocation(void)
{
    long fd = call(2, ADDRESS("/user/allocated"), O_CREAT | O_RDWR, 0600, 0, 0, 0);
    struct stat st;
    char byte = 1;
    if (fd < 0 || call(285, fd, 0, 4096, 4096, 0, 0) ||
        call(285, fd, 0, 0, 1, 0, 0) ||
        call(5, fd, ADDRESS(&st), 0, 0, 0, 0) || st.st_size != 8192 ||
        call(0, fd, ADDRESS(&byte), 1, 0, 0, 0) != 1 || byte)
        return 7;
    return 0;
}

void _start(void)
{
    int status = check_mapping();
    if (!status)
        status = check_preallocation();
    call(60, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
