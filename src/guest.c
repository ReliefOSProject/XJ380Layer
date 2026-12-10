// SPDX-License-Identifier: Apache-2.0
#include "elf.h"
#include "gui.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "blink/bus.h"
#include "blink/flag.h"
#include "blink/endian.h"
#include "blink/machine.h"
#include "blink/map.h"

struct guest *current_guest;

int file_image(const char *path, void **image, size_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd == -1)
        return -errno;

    int result = 0;
    struct stat st;
    if (fstat(fd, &st) == -1)
        result = -errno;
    else if (!S_ISREG(st.st_mode))
        result = -ENOEXEC;
    else if (st.st_size > XJ_IMAGE_LIMIT)
        result = -EFBIG;
    else {
        *image = malloc(st.st_size ? (size_t)st.st_size : 1);
        if (!*image)
            result = -ENOMEM;
    }

    if (!result) {
        *size = (size_t)st.st_size;
        size_t offset = 0;
        while (offset < *size) {
            ssize_t count = read(fd, (char *)*image + offset, *size - offset);
            if (count == -1 && errno == EINTR)
                continue;
            if (count <= 0) {
                result = count ? -errno : -EIO;
                free(*image);
                *image = NULL;
                break;
            }
            offset += (size_t)count;
        }
    }
    close(fd);
    return result;
}

int guest_check(struct guest *guest, uint64_t address, size_t size, int prot)
{
    if (!size)
        return 0;
    return (address < XJ_ADDRESS_LIMIT && size <= XJ_ADDRESS_LIMIT - address &&
            IsValidMemory(guest->cpu, address, size, prot)) ? 0 : -EFAULT;
}

int guest_read(struct guest *guest, void *out, uint64_t address, size_t size)
{
    if (!size)
        return 0;
    if (address >= XJ_ADDRESS_LIMIT || size > XJ_ADDRESS_LIMIT - address ||
        !IsValidMemory(guest->cpu, address, size, PROT_READ) ||
        CopyFromUser(guest->cpu, out, address, size))
        return -EFAULT;
    return 0;
}

int guest_write(struct guest *guest, uint64_t address, const void *data, size_t size)
{
    if (!size)
        return 0;
    if (address >= XJ_ADDRESS_LIMIT || size > XJ_ADDRESS_LIMIT - address ||
        !IsValidMemory(guest->cpu, address, size, PROT_WRITE) ||
        CopyToUser(guest->cpu, address, (void *)data, size))
        return -EFAULT;
    return 0;
}

int guest_string(struct guest *guest, uint64_t address, char *out, size_t size)
{
    size_t remaining = size;
    while (remaining) {
        size_t count = XJ_PAGE - (address & (XJ_PAGE - 1));
        if (count > remaining)
            count = remaining;
        int error = guest_read(guest, out, address, count);
        if (error)
            return error;
        if (memchr(out, 0, count))
            return 0;
        remaining -= count;
        address += count;
        out += count;
    }
    return -ENAMETOOLONG;
}

int64_t guest_call(struct guest *guest, uint64_t address, const uint64_t a[6])
{
    enum { CALL_STACK_SIZE = 128 * 1024 };
    if (guest_check(guest, address, 1, PROT_EXEC))
        return -EFAULT;
    if (!guest->function_stack) {
        guest->function_stack = guest_alloc(guest, CALL_STACK_SIZE, PROT_READ | PROT_WRITE);
        if (!guest->function_stack)
            return -ENOMEM;
    }
    const uint64_t sentinel = XJ_ADDRESS_LIMIT - 1;
    struct Machine *machine = guest->cpu;
    uint64_t top = guest->call_depth ? (Get64(machine->sp) - 128) & ~UINT64_C(15)
                                     : guest->function_stack + CALL_STACK_SIZE;
    if (top < guest->function_stack + XJ_PAGE || top > guest->function_stack + CALL_STACK_SIZE)
        return -EFAULT;
    uint64_t stack = top - 8;
    int error = guest_write(guest, stack, &sentinel, 8);
    if (error)
        return error;

    uint64_t ip = machine->ip;
    uint32_t flags = machine->flags, mxcsr = machine->mxcsr;
    struct MachineFpu fpu = machine->fpu;
    unsigned char regs[sizeof(machine->beg)], xmm[sizeof(machine->xmm)];
    memcpy(regs, machine->beg, sizeof(regs));
    memcpy(xmm, machine->xmm, sizeof(xmm));
    Put64(machine->sp, stack);
    Put64(machine->di, a[0]);
    Put64(machine->si, a[1]);
    Put64(machine->dx, a[2]);
    Put64(machine->cx, a[3]);
    Put64(machine->r8, a[4]);
    Put64(machine->r9, a[5]);
    machine->ip = address;
    guest->call_depth++;
    while (machine->ip != sentinel)
        ExecuteInstruction(machine);
    guest->call_depth--;
    int64_t result = (int64_t)Get64(machine->ax);
    machine->ip = ip;
    machine->flags = flags;
    machine->mxcsr = mxcsr;
    machine->fpu = fpu;
    memcpy(machine->beg, regs, sizeof(regs));
    memcpy(machine->xmm, xmm, sizeof(xmm));
    return result;
}

_Noreturn void guest_exit(struct guest *guest, int status)
{
    guest->status = status & 255;
    siglongjmp(guest->cpu->onhalt, 1);
}

int guest_execute(const void *image, size_t size, char *const argv[], char *const env[],
                  const struct run_options *options)
{
    struct guest *guest = calloc(1, sizeof(*guest));
    if (!guest)
        return -ENOMEM;
    guest->trace = getenv("XJ380_TRACE") != NULL;
    guest->options = options;
    int result = volume_open(&guest->volume);
    if (result) {
        free(guest);
        return result;
    }
    strcpy(guest->cwd, "/");
    if (options->cwd) {
        struct node node;
        result = volume_path("/", options->cwd, guest->cwd);
        if (!result)
            result = volume_stat(&guest->volume, guest->cwd, &node);
        if (!result && !S_ISDIR(node.mode))
            result = -ENOTDIR;
    }
    if (!result)
        result = files_init(guest);
    if (result)
        goto out;

    FLAG_nolinear = true;
    InitMap();
    InitBus();

    struct System *system = NewSystem(XED_MACHINE_MODE_LONG);
    struct Machine *machine = system ? NewMachine(system, NULL) : NULL;
    result = -ENOMEM;
    if (machine) {
        current_guest = guest;
        guest->cpu = g_machine = machine;
        machine->canhalt = true;
        if (sigsetjmp(machine->onhalt, 1) == 0) {
            result = guest_load(guest, image, size, argv, env);
            if (!result) {
                for (;;) {
                    gui_poll(guest);
                    for (unsigned i = 0; i < 4096; i++)
                        ExecuteInstruction(machine);
                }
            }
        } else {
            result = guest->status;
        }
        FreeMachine(machine);
        current_guest = NULL;
    } else if (system) {
        FreeSystem(system);
    }
out:
    gui_close(guest, 0);
    rtld_close(guest);
    xapi_files_reset(guest);
    files_close(guest, false);
    volume_close(&guest->volume);
    free(guest);
    return result;
}

_Noreturn void TerminateSignal(struct Machine *machine, int signal, int code)
{
    fprintf(stderr, "xj380: guest signal %d (%d) at %#llx\n",
            signal, code, (unsigned long long)machine->ip);
    guest_exit(current_guest, 128 + signal);
}
