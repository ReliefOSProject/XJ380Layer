// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "blink/endian.h"
#include "blink/machine.h"

static uint64_t page_size(uint64_t bytes)
{
    return (bytes + XJ_PAGE - 1) & ~((uint64_t)XJ_PAGE - 1);
}

static int page_range(uint64_t addr, uint64_t bytes)
{
    return (addr >= XJ_PAGE && addr < XJ_ADDRESS_LIMIT &&
            !(addr % XJ_PAGE) && bytes && bytes <= XJ_ADDRESS_LIMIT - addr);
}

uint64_t guest_alloc(struct guest *guest, uint64_t bytes, int prot)
{
    if (!bytes || bytes > XJ_ADDRESS_LIMIT)
        return 0;
    bytes = page_size(bytes);
    struct System *sys = guest->cpu->system;
    int64_t addr = FindVirtual(sys, sys->automap, bytes);
    if (addr < 0 || !page_range((uint64_t)addr, bytes) ||
        ReserveVirtual(sys, addr, bytes, SetProtection(prot), -1, 0, false, false) < 0)
        return 0;
    sys->automap = (uint64_t)addr + bytes;
    return (uint64_t)addr;
}

int guest_release(struct guest *guest, uint64_t addr, uint64_t bytes)
{
    if (!page_range(addr, bytes))
        return -EINVAL;
    return FreeVirtual(guest->cpu->system, addr, page_size(bytes)) == -1 ? -errno : 0;
}

static int64_t map_region(struct guest *guest, const uint64_t a[6])
{
    uint64_t addr = a[0], size = a[1];
    int prot = (int)a[2], flags = (int)a[3], fd = (int)a[4];
    if (!size || size > XJ_ADDRESS_LIMIT || a[2] > 7 || a[5] % XJ_PAGE ||
        (flags & MAP_TYPE) == 0 || (flags & MAP_TYPE) > MAP_PRIVATE)
        return -EINVAL;
    size = page_size(size);

    struct file *file = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        if (fd < 0 || fd >= XJ_FDS || !(file = guest->fds[fd].file) ||
            (!file->inode && !file->memfd) || (file->flags & O_ACCMODE) == O_WRONLY)
            return -EBADF;
        if (a[5] > (uint64_t)INT64_MAX - size)
            return -EOVERFLOW;
        if ((flags & MAP_TYPE) == MAP_SHARED && !file->memfd && (prot & PROT_WRITE))
            return -ENOTSUP;
    }

    struct System *sys = guest->cpu->system;
    bool shared_memfd = file && file->memfd && (flags & MAP_TYPE) == MAP_SHARED;
    unsigned initial = file && !shared_memfd ? PROT_READ | PROT_WRITE : (unsigned)prot;
    void *validated = MAP_FAILED;
    if (shared_memfd) {
        // Check backing-file permissions and seals before replacing guest pages.
        validated = mmap(NULL, size, prot & ~PROT_EXEC, MAP_SHARED, file->host, (off_t)a[5]);
        if (validated == MAP_FAILED)
            return -errno;
    }
    int error = 0;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (!page_range(addr, size))
            error = -EINVAL;
        else if ((flags & MAP_FIXED_NOREPLACE) && !IsFullyUnmapped(sys, addr, size))
            error = -EEXIST;
    } else {
        int64_t free_address = FindVirtual(sys, sys->automap, size);
        if (free_address < 0 || !page_range(free_address, size))
            error = -ENOMEM;
        addr = free_address;
    }
    if (!error && ReserveVirtual(sys, addr, size, SetProtection(initial),
                                 shared_memfd ? file->host : -1, shared_memfd ? a[5] : 0,
                                 shared_memfd, (flags & MAP_FIXED) != 0) < 0)
        error = -errno;
    if (shared_memfd)
        munmap(validated, size);
    if (error)
        return error;
    if (!(flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)))
        sys->automap = addr + size;

    if (file && !shared_memfd) {
        char buffer[8192];
        for (uint64_t offset = 0; offset < size;) {
            size_t bytes = size - offset < sizeof(buffer) ? size - offset : sizeof(buffer);
            int64_t position = (int64_t)(a[5] + offset);
            ssize_t result = file->memfd ? pread(file->host, buffer, bytes, position)
                : volume_read(&guest->volume, file->inode, buffer, bytes, position);
            if (file->memfd && result < 0)
                result = -errno;
            if (result <= 0) {
                error = (int)result;
                break;
            }
            size_t length = (size_t)result;
            error = guest_write(guest, addr + offset, buffer, length);
            if (error)
                break;
            offset += length;
        }
        if (!error && ProtectVirtual(sys, addr, size, prot, false) == -1)
            error = -errno;
    }
    if (error) {
        guest_release(guest, addr, size);
        return error;
    }
    return (int64_t)addr;
}

static int64_t change_break(struct guest *guest, uint64_t end)
{
    uint64_t old = guest->program_break;
    if (end < guest->brk_base || end >= XJ_ADDRESS_LIMIT)
        return old;
    uint64_t from = page_size(old), to = page_size(end);
    if (from < to &&
        (!IsFullyUnmapped(guest->cpu->system, from, to - from) ||
         ReserveVirtual(guest->cpu->system, from, to - from, PAGE_U | PAGE_RW | PAGE_XD,
                        -1, 0, false, false) == -1))
        return old;
    if (from > to && guest_release(guest, to, from - to))
        return old;
    guest->program_break = end;
    return (int64_t)end;
}

int64_t memory_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    switch (number) {
    case 9:
        return map_region(guest, a);
    case 10:
        if (a[2] > 7 || !page_range(a[0], a[1]))
            return -EINVAL;
        return ProtectVirtual(guest->cpu->system, a[0], page_size(a[1]), (int)a[2],
                              false) < 0 ? -errno : 0;
    case 11:
        return guest_release(guest, a[0], a[1]);
    case 12:
        return change_break(guest, a[0]);
    case 26:
        if ((a[2] & ~(uint64_t)(MS_SYNC | MS_ASYNC | MS_INVALIDATE)) ||
            ((a[2] & MS_SYNC) && (a[2] & MS_ASYNC)) ||
            (a[0] % XJ_PAGE) || a[0] >= XJ_ADDRESS_LIMIT || a[1] > XJ_ADDRESS_LIMIT - a[0])
            return -EINVAL;
        if (!a[1])
            return 0;
        return SyncVirtual(guest->cpu->system, a[0], page_size(a[1]), (int)a[2]) < 0 ? -errno : 0;
    case 28:
        return page_range(a[0], a[1]) ? 0 : -EINVAL;
    case 158:
        switch (a[0]) {
        case 0x1001:
        case 0x1002:
            if (a[1] >= XJ_ADDRESS_LIMIT)
                return -EPERM;
            if (a[0] == 0x1001)
                guest->cpu->gs.base = a[1];
            else
                guest->cpu->fs.base = a[1];
            return 0;
        case 0x1003:
            return guest_write(guest, a[1], &guest->cpu->fs.base, sizeof(uint64_t));
        case 0x1004:
            return guest_write(guest, a[1], &guest->cpu->gs.base, sizeof(uint64_t));
        default:
            return -EINVAL;
        }
    case 7441:
        return guest_alloc(guest, a[0], PROT_READ | PROT_WRITE);
    case 7442:
        return guest_release(guest, a[0], a[1]);
    case 7443:
        return map_region(guest, (const uint64_t[]){a[0], a[1],
            1 | ((a[2] & 2) ? 2 : 0) | ((a[2] >> 63) ? 0 : 4),
            MAP_PRIVATE | MAP_ANONYMOUS | (a[0] ? MAP_FIXED_NOREPLACE : 0), 0, 0});
    default:
        return XJ_UNHANDLED;
    }
}
