// SPDX-License-Identifier: Apache-2.0
#include "elf.h"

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
#define DSO_SPAN (64 * 1024 * 1024)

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
        (elf->e_type != ET_EXEC && elf->e_type != ET_DYN) || elf->e_ehsize != sizeof(*elf) ||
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

static int read_notes(const void *image, size_t size, const Elf64_Phdr *notes, unsigned *abi)
{
    if (notes->p_offset > size || notes->p_filesz > size - notes->p_offset)
        return -ENOEXEC;
    const unsigned char *data = (const unsigned char *)image + notes->p_offset;
    for (size_t off = 0; off < notes->p_filesz;) {
        Elf64_Nhdr note;
        if (notes->p_filesz - off < sizeof(note))
            return -ENOEXEC;
        memcpy(&note, data + off, sizeof(note));
        off += sizeof(note);
        size_t name_size = ((size_t)note.n_namesz + 3) & ~(size_t)3;
        size_t value_size = ((size_t)note.n_descsz + 3) & ~(size_t)3;
        if (name_size + value_size > notes->p_filesz - off)
            return -ENOEXEC;
        if (note.n_type == 1 && note.n_namesz == 6 && !memcmp(data + off, "XJ380", 6)) {
            if (note.n_descsz != sizeof(*abi) || *abi)
                return -ENOEXEC;
            memcpy(abi, data + off + name_size, sizeof(*abi));
            if (!*abi)
                return -ENOEXEC;
        }
        off += name_size + value_size;
    }
    return 0;
}

static int tls_segment(const Elf64_Phdr *tls, const Elf64_Phdr *program, size_t count,
                       struct elf_object *obj)
{
    uint64_t alignment = tls->p_align ? tls->p_align : 1;
    if (obj->tls_align || alignment > 2 * 1024 * 1024 || (alignment & (alignment - 1)) ||
        tls->p_vaddr % alignment || tls->p_memsz > 1024 * 1024 || tls->p_filesz > tls->p_memsz)
        return -ENOEXEC;
    // A .tbss-only segment needs no bytes from any PT_LOAD.
    bool mapped = !tls->p_filesz;
    for (size_t i = 0; !mapped && i < count; i++) {
        const Elf64_Phdr *load = &program[i];
        if (load->p_type != PT_LOAD || !(load->p_flags & PF_R) || tls->p_vaddr < load->p_vaddr)
            continue;
        uint64_t offset = tls->p_vaddr - load->p_vaddr;
        mapped = offset <= load->p_filesz && tls->p_filesz <= load->p_filesz - offset &&
            load->p_offset <= UINT64_MAX - offset && load->p_offset + offset == tls->p_offset;
    }
    if (!mapped)
        return -ENOEXEC;
    obj->tls_addr = tls->p_vaddr;
    obj->tls_files = tls->p_filesz;
    obj->tls_size = tls->p_memsz;
    obj->tls_align = alignment;
    return 0;
}

static int image_layout(const void *image, size_t size, const Elf64_Ehdr *elf,
                        const Elf64_Phdr *program, bool library, struct elf_object *obj)
{
    obj->first = STACK_TOP;
    bool entry_valid = library;
    bool interpreter = false;
    static const char interpreter_name[] = "/system/lib/ld-xj380-x86_64.so.1";
    for (size_t i = 0; i < elf->e_phnum; i++) {
        const Elf64_Phdr *segment = &program[i];
        uint64_t address = segment->p_vaddr;
        uint64_t end = STACK_TOP - STACK_SIZE;
        if (segment->p_type == PT_INTERP) {
            if (library || interpreter || segment->p_filesz != sizeof(interpreter_name) ||
                segment->p_offset > size || segment->p_filesz > size - segment->p_offset ||
                memcmp((const char *)image + segment->p_offset, interpreter_name,
                       sizeof(interpreter_name)))
                return -ENOTSUP;
            interpreter = true;
        } else if (segment->p_type == PT_NOTE) {
            int error = read_notes(image, size, segment, &obj->abi);
            if (error)
                return error;
        } else if (segment->p_type == PT_TLS) {
            int error = tls_segment(segment, program, elf->e_phnum, obj);
            if (error)
                return error;
        } else if (segment->p_type == PT_DYNAMIC || segment->p_type == PT_GNU_RELRO) {
            if (address >= end || segment->p_memsz > end - address)
                return -ENOEXEC;
            if (segment->p_type == PT_DYNAMIC) {
                obj->dynamic = address;
                obj->dynamic_size = segment->p_memsz;
            } else {
                obj->relro_start = page_start(address);
                obj->relro_end = page_end(address + segment->p_memsz);
            }
        }
        if (segment->p_type != PT_LOAD || !segment->p_memsz)
            continue;
        if (address >= end || (elf->e_type == ET_EXEC && address < XJ_PAGE) ||
            segment->p_memsz > end - address || segment->p_offset > size ||
            segment->p_filesz > size - segment->p_offset || segment->p_filesz > segment->p_memsz ||
            (address % XJ_PAGE) != (segment->p_offset % XJ_PAGE))
            return -ENOEXEC;
        uint64_t start = page_start(address);
        end = page_end(address + segment->p_memsz);
        if (start < obj->first)
            obj->first = start;
        if (end > obj->last)
            obj->last = end;
        if ((segment->p_flags & PF_X) && elf->e_entry >= address &&
            elf->e_entry - address < segment->p_memsz)
            entry_valid = true;
    }
    if (library && elf->e_type != ET_DYN)
        return -ENOEXEC;
    if ((interpreter || library) && (!obj->abi || !obj->dynamic_size))
        return -ENOEXEC;
    if (obj->abi > 3 || (obj->tls_align && (library || interpreter) && obj->abi < 2))
        return -ENOTSUP;
    if (!entry_valid || obj->first >= obj->last ||
        obj->last - obj->first > (library || interpreter ? DSO_SPAN : IMAGE_SPAN) ||
        (!interpreter && !library && (elf->e_type != ET_EXEC || obj->dynamic_size)))
        return -ENOEXEC;
    return 0;
}

static int load_segments(struct guest *guest, const void *image, const Elf64_Ehdr *elf,
                         const Elf64_Phdr *program, struct elf_object *obj)
{
    uint64_t first = obj->first, last = obj->last;
    struct System *system = guest->cpu->system;
    if (elf->e_type == ET_DYN) {
        int64_t address = FindVirtual(system, system->automap, last - first);
        if (address < 0)
            return -errno;
        if ((uint64_t)address < first || (uint64_t)address >= STACK_TOP - STACK_SIZE ||
            last - first > STACK_TOP - STACK_SIZE - (uint64_t)address)
            return -ENOEXEC;
        obj->base = (uint64_t)address - first;
        system->automap = last + obj->base;
    }
    if (!IsFullyUnmapped(system, first + obj->base, last - first))
        return -ENOEXEC;
    size_t pages = (last - first) / XJ_PAGE;
    unsigned char *protection = calloc(pages, 1);
    if (!protection)
        return -ENOMEM;

    int result = 0;
    if (ReserveVirtual(system, first + obj->base, last - first, PAGE_U | PAGE_RW | PAGE_XD,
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
            result = guest_write(guest, start + obj->base,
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
        uint64_t address = obj->base + first + start * XJ_PAGE;
        if (obj->dynamic_size && (protection[start] & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC)) {
            result = -ENOEXEC;
            break;
        }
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
        obj->first += obj->base;
        obj->last += obj->base;
        obj->entry = elf->e_entry + obj->base;
    }
    return result;
}

int elf_map(struct guest *guest, const void *image, size_t size, bool library, struct elf_object *obj)
{
    Elf64_Ehdr elf;
    Elf64_Phdr *program;
    int result = read_headers(image, size, &elf, &program);
    if (result)
        return result;
    *obj = (struct elf_object){0};
    result = image_layout(image, size, &elf, program, library, obj);
    if (!result)
        result = load_segments(guest, image, &elf, program, obj);
    free(program);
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

static int build_stack(struct guest *guest, char *const argv[], char *const env[],
                       const struct elf_object *obj)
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

    const uint64_t aux[] = {AT_PAGESZ, XJ_PAGE, AT_ENTRY, obj->entry,
                            AT_EXECFN, argc ? args[0] : 0, AT_NULL, 0};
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

    guest->env_vector = env_ptr;
    if (obj->dynamic_size) {
        Put64(cpu->sp, stack);
        guest->initializer[0] = argc;
        guest->initializer[1] = arg_ptr;
        guest->initializer[2] = env_ptr;
        goto out;
    }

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

static int static_tls(struct guest *guest, const struct elf_object *image)
{
    uint64_t align = image->tls_align;
    uint64_t span = (image->tls_size + align - 1) & ~(align - 1);
    uint64_t length = span + align + 16;
    uint64_t mapping = guest_alloc(guest, length, PROT_READ | PROT_WRITE);
    if (!mapping)
        return -ENOMEM;
    uint64_t fs = (mapping + span + align - 1) & ~(align - 1);
    int error = guest_write(guest, fs, &fs, sizeof(fs));

    // x86-64 local-exec offsets are relative to the end of the TLS block.
    unsigned char page[XJ_PAGE];
    for (uint64_t offset = 0; !error && offset < image->tls_files;) {
        size_t count = image->tls_files - offset;
        if (count > sizeof(page))
            count = sizeof(page);
        error = guest_read(guest, page, image->tls_addr + offset, count);
        if (!error)
            error = guest_write(guest, fs - span + offset, page, count);
        offset += count;
    }
    if (!error)
        guest->cpu->fs.base = fs;
    return error;
}

int guest_load(struct guest *guest, const void *image, size_t size,
               const char *name, char *const argv[], char *const env[])
{
    struct Machine *cpu = guest->cpu;
    cpu->flags = SetFlag(cpu->flags, FLAGS_IF, 1);
    cpu->system->cr0 = CR0_PE | CR0_MP | CR0_ET | CR0_PG;
    cpu->system->cr3 = AllocatePageTable(cpu->system);
    cpu->system->automap = UINT64_C(0x100000000);

    struct elf_object main;
    int error = elf_map(guest, image, size, false, &main);
    if (!error) {
        cpu->ip = main.entry;
        cpu->system->brk = main.last;
        guest->brk_base = guest->program_break = main.last;
        // Keep automatic mappings away from the executable's growing heap.
        if (main.base)
            cpu->system->automap += DSO_SPAN;
        if (main.dynamic_size)
            error = rtld_prepare(guest, &main, name);
        else if (main.tls_align)
            error = static_tls(guest, &main);
    }
    if (!error)
        error = build_stack(guest, argv, env, &main);
    return error;
}
