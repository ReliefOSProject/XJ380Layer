// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "blink/endian.h"
#include "blink/flags.h"
#include "blink/machine.h"

extern struct guest *current_guest;

static int64_t stdio_io(struct guest *guest, int fd, uint64_t address, uint64_t size, int writing)
{
    char buffer[8192];
    if (fd < 0 || fd > 2)
        return -EBADF;
    if (size > sizeof(buffer))
        size = sizeof(buffer);
    if (writing) {
        int error = guest_read(guest, buffer, address, size);
        if (error)
            return error;
        ssize_t count = write(fd, buffer, size);
        return count < 0 ? -errno : count;
    }
    if (size && !IsValidMemory(guest->cpu, address, size, PROT_WRITE))
        return -EFAULT;
    ssize_t count = read(fd, buffer, size);
    if (count < 0)
        return -errno;
    int error = guest_write(guest, address, buffer, count);
    return error ? error : count;
}

static int64_t dispatch(struct guest *guest, uint64_t number, const uint64_t args[6])
{
    switch (number) {
    case 0:
        return stdio_io(guest, (int)args[0], args[1], args[2], 0);
    case 1:
        return stdio_io(guest, (int)args[0], args[1], args[2], 1);
    case 60:
    case 231:
        guest_exit(guest, (int)args[0]);
    default:
        return -ENOSYS;
    }
}

void __wrap_OpSyscall(P)
{
    (void)rde;
    (void)disp;
    (void)uimm0;
    uint64_t number = Get64(m->ax);
    const uint64_t args[] = {Get64(m->di), Get64(m->si), Get64(m->dx),
                             Get64(m->r10), Get64(m->r8), Get64(m->r9)};
    Put64(m->cx, m->ip);
    Put64(m->r11, ExportFlags(m->flags));
    int64_t result = dispatch(current_guest, number, args);
    if (current_guest->trace)
        fprintf(stderr, "xj380: syscall %" PRIu64 " -> %" PRId64 "\n", number, result);
    Put64(m->ax, result);
}
