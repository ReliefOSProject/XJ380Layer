// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <elf.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "blink/endian.h"
#include "blink/machine.h"
#include "blink/flags.h"

#define STACK_TOP UINT64_C(0x7fff00000000)
#define STACK_SIZE (8 * 1024 * 1024)
#define IMAGE_SPAN (512 * 1024 * 1024)

static uint64_t page_start(uint64_t address)
{
    return address & ~((uint64_t)XJ_PAGE - 1);
}

static uint64_t page_end(uint64_t address)
{
    return page_start(address + XJ_PAGE - 1);
}

static int read_headers(const void *image, size_t size, Elf64_Ehdr *elf, Elf64_Phdr **program)
{
    if (size < sizeof(*elf))
        return -ENOEXEC;
    memcpy(elf, image, sizeof(*elf));

    static const unsigned char magic[] = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT};
    if (memcmp(elf->e_ident, magic, sizeof(magic)) ||
        elf->e_machine != EM_X86_64 || elf->e_version != EV_CURRENT ||
        elf->e_type != ET_EXEC || elf->e_ehsize != sizeof(*elf) ||
        elf->e_phentsize != sizeof(Elf64_Phdr) || elf->e_phnum == 0 ||
        elf->e_phnum > 1024 || elf->e_phoff > size)
        return -ENOEXEC;

    size_t length = elf->e_phnum * sizeof(Elf64_Phdr);
    if (length > size - elf->e_phoff)
        return -ENOEXEC;
    *program = malloc(length);
    if (!*program)
        return -ENOMEM;
    memcpy(*program, (const char *)image + elf->e_phoff, length);
    return 0;
}

static int load_segments(struct guest *guest, const void *image, size_t size,
                         const Elf64_Ehdr *elf, const Elf64_Phdr *program)
{
    uint64_t first = STACK_TOP;
    uint64_t last = 0;
    int entry_valid = 0;

    for (size_t i = 0; i < elf->e_phnum; i++) {
        const Elf64_Phdr *segment = &program[i];
        if (segment->p_type == PT_INTERP)
            return -ENOTSUP;
        if (segment->p_type != PT_LOAD || !segment->p_memsz)
            continue;
        uint64_t address = segment->p_vaddr;
        if (address < XJ_PAGE || address >= STACK_TOP - STACK_SIZE ||
            segment->p_memsz > STACK_TOP - STACK_SIZE - address ||
            segment->p_offset > size || segment->p_filesz > size - segment->p_offset ||
            segment->p_filesz > segment->p_memsz ||
            (address % XJ_PAGE) != (segment->p_offset % XJ_PAGE))
            return -ENOEXEC;

        uint64_t start = page_start(address);
        uint64_t end = page_end(address + segment->p_memsz);
        if (start < first)
            first = start;
        if (end > last)
            last = end;
        if ((segment->p_flags & PF_X) && elf->e_entry >= address &&
            elf->e_entry - address < segment->p_memsz)
            entry_valid = 1;
    }

    if (!entry_valid || last - first > IMAGE_SPAN)
        return -ENOEXEC;

    struct System *system = guest->cpu->system;
    size_t pages = (last - first) / XJ_PAGE;
    unsigned char *protection = calloc(pages, 1);
    if (!protection)
        return -ENOMEM;

    int result = 0;
    if (ReserveVirtual(system, first, last - first, PAGE_U | PAGE_RW | PAGE_XD,
                       -1, 0, false, false) == -1)
        result = -errno;

    for (size_t i = 0; !result && i < elf->e_phnum; i++) {
        const Elf64_Phdr *segment = &program[i];
        if (segment->p_type != PT_LOAD || !segment->p_memsz)
            continue;

        uint64_t address = segment->p_vaddr;
        uint64_t start = page_start(address);
        uint64_t end = page_end(address + segment->p_memsz);
        uint64_t skew = address - start;
        if (segment->p_filesz) {
            result = guest_write(guest, start,
                                 (const char *)image + segment->p_offset - skew,
                                 segment->p_filesz + skew);
        }

        int prot = ((segment->p_flags & PF_R) ? PROT_READ : 0) |
                   ((segment->p_flags & PF_W) ? PROT_WRITE : 0) |
                   ((segment->p_flags & PF_X) ? PROT_EXEC : 0);
        for (size_t page = (start - first) / XJ_PAGE; page < (end - first) / XJ_PAGE; page++)
            protection[page] |= (unsigned char)(prot | 0x80);
    }

    for (size_t start = 0; !result && start < pages;) {
        size_t end = start + 1;
        while (end < pages && protection[start] == protection[end])
            end++;
        uint64_t address = first + start * XJ_PAGE;
        size_t bytes = (end - start) * XJ_PAGE;
        int rc = protection[start]
                     ? ProtectVirtual(system, address, bytes, protection[start] & 0x7f, false)
                     : FreeVirtual(system, address, bytes);
        if (rc == -1)
            result = -errno;
        start = end;
    }
    free(protection);
    if (!result) {
        guest->cpu->ip = elf->e_entry;
        system->brk = last;
        guest->brk_base = guest->program_break = last;
        system->automap = UINT64_C(0x100000000);
    }
    return result;
}

static int stack_vector(struct guest *guest, uint64_t *stack, char *const vector[],
                        uint64_t offsets[], size_t *count)
{
    *count = 0;
    for (; vector && vector[*count]; (*count)++) {
        if (*count == XJ_VECTOR_LIMIT)
            return -E2BIG;
        size_t length = strlen(vector[*count]) + 1;
        if (length > *stack - (STACK_TOP - STACK_SIZE))
            return -E2BIG;
        *stack -= length;
        int error = guest_write(guest, *stack, vector[*count], length);
        if (error)
            return error;
        offsets[*count] = *stack;
    }
    offsets[*count] = 0;
    return 0;
}

static int build_stack(struct guest *guest, char *const argv[], char *const env[])
{
    struct Machine *cpu = guest->cpu;
    uint64_t stack = STACK_TOP;
    if (ReserveVirtual(cpu->system, stack - STACK_SIZE, STACK_SIZE,
                       PAGE_U | PAGE_RW | PAGE_XD, -1, 0, false, false) == -1)
        return -errno;

    uint64_t *args = malloc(2 * (XJ_VECTOR_LIMIT + 1) * sizeof(*args));
    if (!args)
        return -ENOMEM;
    uint64_t *vars = args + XJ_VECTOR_LIMIT + 1;
    size_t argc, envc;
    int error = stack_vector(guest, &stack, argv, args, &argc);
    if (!error)
        error = stack_vector(guest, &stack, env, vars, &envc);
    if (error)
        goto out;

    const uint64_t aux[] = {AT_PAGESZ, XJ_PAGE, AT_NULL, 0};
    size_t total = 8 + (argc + envc + 2) * 8 + sizeof(aux);
    if (stack - (STACK_TOP - STACK_SIZE) < total + 16) {
        error = -E2BIG;
        goto out;
    }

    stack = (stack - total) & ~UINT64_C(15);
    uint64_t arg_ptr = stack + 8;
    uint64_t env_ptr = arg_ptr + (argc + 1) * 8;
    if ((error = guest_write(guest, stack, &(uint64_t){argc}, 8)) ||
        (error = guest_write(guest, arg_ptr, args, (argc + 1) * 8)) ||
        (error = guest_write(guest, env_ptr, vars, (envc + 1) * 8)) ||
        (error = guest_write(guest, env_ptr + (envc + 1) * 8, aux, sizeof(aux))))
        goto out;

    // The native XJ380 static entry receives the vectors as System V arguments.
    // Supply a zero return address at the alignment of a normal C function call.
    stack -= 8;
    if ((error = guest_write(guest, stack, &(uint64_t){0}, 8)))
        goto out;
    Put64(cpu->sp, stack);
    Put64(cpu->di, argc);
    Put64(cpu->si, arg_ptr);
    Put64(cpu->dx, env_ptr);
out:
    free(args);
    return error;
}

int guest_load(struct guest *guest, const void *image, size_t size,
               char *const argv[], char *const env[])
{
    Elf64_Ehdr elf;
    Elf64_Phdr *program;
    int error = read_headers(image, size, &elf, &program);
    if (error)
        return error;

    struct Machine *cpu = guest->cpu;
    cpu->flags = SetFlag(cpu->flags, FLAGS_IF, 1);
    cpu->system->cr0 = CR0_PE | CR0_MP | CR0_ET | CR0_PG;
    cpu->system->cr3 = AllocatePageTable(cpu->system);
    error = load_segments(guest, image, size, &elf, program);
    free(program);
    if (!error)
        error = build_stack(guest, argv, env);
    return error;
}
