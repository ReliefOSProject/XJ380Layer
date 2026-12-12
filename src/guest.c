// SPDX-License-Identifier: Apache-2.0
#include "elf.h"
#include "gui.h"
#include "clipboard.h"
#include "environment.h"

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
    if (guest_check(guest, address, 1, PROT_EXEC))
        return -EFAULT;
    if (!guest->function_stack) {
        guest->function_stack = guest_alloc(guest, XJ_CALL_STACK_SIZE, PROT_READ | PROT_WRITE);
        if (!guest->function_stack)
            return -ENOMEM;
    }
    const uint64_t sentinel = XJ_ADDRESS_LIMIT - 1;
    struct Machine *machine = guest->cpu;
    uint64_t top = guest->call_depth ? (Get64(machine->sp) - 128) & ~UINT64_C(15)
                                     : guest->function_stack + XJ_CALL_STACK_SIZE;
    if (top < guest->function_stack + XJ_PAGE || top > guest->function_stack + XJ_CALL_STACK_SIZE)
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
    siglongjmp(guest->cpu->onhalt, guest->active_thread ? 3 : 1);
}

static struct Machine *new_cpu(void)
{
    struct System *system = NewSystem(XED_MACHINE_MODE_LONG);
    struct Machine *cpu = system ? NewMachine(system, NULL) : NULL;
    if (!cpu && system)
        FreeSystem(system);
    return cpu;
}

int guest_stage_exec(struct guest *guest, const char *path, char *const argv[], char *const env[], const char *cwd)
{
    void *image = NULL;
    size_t size = 0;
    int error = volume_image(&guest->volume, path, &image, &size);
    if (error)
        return error;
    struct Machine *cpu = new_cpu();
    if (!cpu) {
        free(image);
        return -ENOMEM;
    }
    struct guest next = {.cpu = cpu, .volume = guest->volume};
    strcpy(next.cwd, cwd ? cwd : guest->cwd);
    struct Machine *previous = guest->cpu;
    g_machine = cpu;
    error = guest_load(&next, image, size, path, argv, env);
    free(image);
    if (error) {
        rtld_close(&next);
        FreeMachine(cpu);
        g_machine = previous;
        return error;
    }
    g_machine = previous;
    guest->replacement = cpu;
    rtld_close(guest);
    guest->rtld = next.rtld;
    memcpy(guest->initializer, next.initializer, sizeof(guest->initializer));
    guest->env_vector = next.env_vector;
    guest->brk_base = next.brk_base;
    guest->program_break = next.program_break;
    if (cwd)
        strcpy(guest->cwd, next.cwd);
    task_register(guest, path);
    return 0;
}

static int run_cpu(struct guest *guest)
{
    for (;;) {
        struct Machine *cpu = guest->cpu;
        cpu->canhalt = true;
        switch (sigsetjmp(cpu->onhalt, 1)) {
        case 0: {
            int error = guest->rtld ? rtld_start(guest, guest->initializer) : 0;
            if (error)
                return error;
            for (;;) {
                guest_signals_poll(guest);
                gui_poll(guest);
                threads_run(guest);
                for (unsigned i = 0; i < 4096; i++)
                    ExecuteInstruction(cpu);
            }
        }
        case 2:
            gui_close(guest, 0);
            guest_fonts_exec(guest);
            audio_close(guest);
            xnet_close(guest);
            clipboard_close(guest, false);
            terminal_reset(guest);
            xapi_files_reset(guest);
            files_close(guest, true);
            threads_close(guest);
            guest_signals_exec(guest, guest->replacement);
            FreeMachine(cpu);
            guest->cpu = g_machine = guest->replacement;
            guest->replacement = NULL;
            guest->function_stack = 0;
            guest->call_depth = 0;
            if (guest->vfork_pipe >= 0) {
                close(guest->vfork_pipe);
                guest->vfork_pipe = -1;
            }
            break;
        default:
            return guest->status;
        }
    }
}

int guest_execute(const void *image, size_t size, char *const argv[], char *const overrides[],
                  const struct run_options *options)
{
    struct guest *guest = calloc(1, sizeof(*guest));
    if (!guest)
        return -ENOMEM;
    guest->trace = getenv("XJ380_TRACE") != NULL;
    guest->vfork_pipe = -1;
    guest->terminal_master = -1;
    guest->file_mask = 0022;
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
    char **env = NULL;
    if (!result)
        result = environment_start(guest, overrides, &env);
    if (!result)
        result = files_init(guest);
    if (result)
        goto out;

    FLAG_nolinear = true;
    InitMap();
    InitBus();

    struct Machine *machine = new_cpu();
    result = -ENOMEM;
    if (machine) {
        current_guest = guest;
        guest->cpu = g_machine = machine;
        result = guest_load(guest, image, size, argv[0], argv, env);
        free(env);
        env = NULL;
        if (!result) {
            guest_signals_start();
            task_register(guest, argv[0]);
            result = run_cpu(guest);
        }
        threads_close(guest);
        guest_signals_discard(guest, guest->cpu);
        FreeMachine(guest->cpu);
        g_machine = NULL;
        current_guest = NULL;
    }
out:
    gui_close(guest, 0);
    guest_fonts_close(guest);
    audio_close(guest);
    xnet_close(guest);
    clipboard_close(guest, false);
    terminal_reset(guest);
    rtld_close(guest);
    xapi_files_reset(guest);
    files_close(guest, false);
    free(env);
    environment_close(guest);
    if (guest->task.pid)
        volume_task_remove(&guest->volume, guest->task.pid);
    volume_close(&guest->volume);
    if (guest->vfork_pipe >= 0)
        close(guest->vfork_pipe);
    free(guest);
    return result;
}

_Noreturn void TerminateSignal(struct Machine *machine, int signal, int code)
{
    fprintf(stderr, "xj380: guest signal %d (%d) at %#llx\n",
            signal, code, (unsigned long long)machine->ip);
    guest_exit(current_guest, 128 + signal);
}
