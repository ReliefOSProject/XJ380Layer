// SPDX-License-Identifier: Apache-2.0
#include "elf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "blink/endian.h"
#include "blink/machine.h"

#ifndef DT_RELR
#define DT_RELR 36
#endif

enum {
    OBJECTS = 32, DEPENDENCIES = 32, SYMBOLS = 65536, TABLE_ENTRIES = 262144,
    TLS_LIMIT = 16 * 1024 * 1024, STUB_SIZE = 16,
};

struct module {
    struct elf_object elf;
    char path[XJ_PATH];
    char soname[XJ_NAME];
    uint64_t tag[DT_NUM];
    uint64_t needed[DEPENDENCIES];
    size_t links[DEPENDENCIES];
    size_t dependency_count, symbols;
    unsigned initialization;
    bool symbolic;
    uint64_t tls_offset;
    void *tls_template;
};

struct rtld {
    struct module modules[OBJECTS];
    size_t count, initialized;
    size_t order[OBJECTS];
    uint64_t stubs, tls_size, tls_align;
    bool finished;
};

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static uint64_t stub(const struct rtld *rtld, uint64_t syscall)
{
    return rtld->stubs + (syscall - XJ_RTLD_FINI) * STUB_SIZE;
}

static int install_stubs(struct guest *guest)
{
    uint64_t address = guest_alloc(guest, XJ_PAGE, PROT_READ | PROT_WRITE);
    if (!address)
        return -ENOMEM;
    guest->rtld->stubs = address;
    for (uint64_t number = XJ_RTLD_FINI; number <= XJ_THREAD_RETURN; number++) {
        unsigned char code[STUB_SIZE] = {0};
        size_t offset = 0;
        if (number == XJ_THREAD_RETURN) {
            code[offset++] = 0x48; // mov %rax, %rdi
            code[offset++] = 0x89;
            code[offset++] = 0xc7;
        }
        code[offset++] = 0xb8; // mov syscall, %eax
        uint32_t immediate = number;
        memcpy(code + offset, &immediate, sizeof(immediate));
        offset += sizeof(immediate);
        code[offset++] = 0x0f;
        code[offset++] = 0x05; // syscall
        code[offset] = 0xc3;   // ret
        int error = guest_write(guest, stub(guest->rtld, number), code, sizeof(code));
        if (error)
            return error;
    }
    return ProtectVirtual(guest->cpu->system, address, XJ_PAGE, PROT_READ | PROT_EXEC, false) < 0
        ? -errno : 0;
}

static bool object_range(const struct module *m, uint64_t relative, uint64_t bytes)
{
    return relative >= m->elf.first - m->elf.base && relative <= m->elf.last - m->elf.base &&
           bytes <= m->elf.last - m->elf.base - relative;
}

static int object_read(struct guest *guest, const struct module *m, uint64_t relative,
                       void *data, size_t bytes)
{
    if (!object_range(m, relative, bytes))
        return -ENOEXEC;
    return guest_read(guest, data, m->elf.base + relative, bytes);
}

static bool relocation_table_valid(const struct module *m, uint64_t offset, uint64_t size)
{
    return offset && size % sizeof(Elf64_Rela) == 0 &&
        size / sizeof(Elf64_Rela) <= TABLE_ENTRIES && object_range(m, offset, size);
}

static int include_relocation_symbols(struct guest *guest, struct module *m,
                                      uint64_t offset, uint64_t size)
{
    if (!size)
        return 0;
    if (!relocation_table_valid(m, offset, size))
        return -ENOEXEC;
    for (uint64_t i = 0; i < size; i += sizeof(Elf64_Rela)) {
        Elf64_Rela rela;
        int error = object_read(guest, m, offset + i, &rela, sizeof(rela));
        if (error)
            return error;
        unsigned type = ELF64_R_TYPE(rela.r_info);
        if (type == R_X86_64_NONE || type == R_X86_64_RELATIVE)
            continue;
        size_t symbol = ELF64_R_SYM(rela.r_info);
        if (symbol >= SYMBOLS)
            return -ENOEXEC;
        if (symbol >= m->symbols)
            m->symbols = symbol + 1;
    }
    return 0;
}

static int symbol_count(struct guest *guest, struct module *m, uint64_t gnu_hash)
{
    if (m->tag[DT_HASH]) {
        uint32_t hash[2];
        if (object_read(guest, m, m->tag[DT_HASH], hash, sizeof(hash)))
            return -ENOEXEC;
        m->symbols = hash[1];
    } else if (gnu_hash) {
        uint32_t hash[4];
        if (object_read(guest, m, gnu_hash, hash, sizeof(hash)) || !hash[0] ||
            hash[0] > SYMBOLS || hash[1] > SYMBOLS || !hash[2] || hash[2] > SYMBOLS)
            return -ENOEXEC;
        uint64_t bucket = gnu_hash + 16 + (uint64_t)hash[2] * 8;
        uint32_t highest = 0;
        for (size_t i = 0; i < hash[0]; i++) {
            uint32_t entry;
            if (object_read(guest, m, bucket + i * 4, &entry, 4) ||
                (entry && (entry < hash[1] || entry >= SYMBOLS)))
                return -ENOEXEC;
            if (entry > highest)
                highest = entry;
        }
        m->symbols = hash[1];
        if (highest) {
            const uint64_t chain = bucket + (uint64_t)hash[0] * 4;
            for (uint32_t index = highest; index < SYMBOLS; index++) {
                uint32_t entry;
                if (object_read(guest, m, chain + (uint64_t)(index - hash[1]) * 4, &entry, 4))
                    return -ENOEXEC;
                if (entry & 1) {
                    m->symbols = index + 1;
                    break;
                }
            }
            if (m->symbols <= highest)
                return -ENOEXEC;
        } else {
            // A GNU hash with empty buckets can omit undefined dynamic symbols.
            int error = include_relocation_symbols(guest, m, m->tag[DT_RELA], m->tag[DT_RELASZ]);
            if (!error)
                error = include_relocation_symbols(guest, m, m->tag[DT_JMPREL], m->tag[DT_PLTRELSZ]);
            if (error)
                return error;
        }
    } else {
        return -ENOEXEC;
    }

    uint64_t start = m->tag[DT_SYMTAB], bytes = m->symbols * sizeof(Elf64_Sym);
    uint64_t strings = m->tag[DT_STRTAB];
    if (!start || !m->symbols || m->symbols > SYMBOLS || !object_range(m, start, bytes) ||
        (start < strings + m->tag[DT_STRSZ] && strings < start + bytes))
        return -ENOEXEC;
    return 0;
}

static int string_at(struct guest *guest, const struct module *m, uint64_t offset,
                     char *out, size_t capacity)
{
    if (offset >= m->tag[DT_STRSZ])
        return -ENOEXEC;
    if (capacity > m->tag[DT_STRSZ] - offset)
        capacity = m->tag[DT_STRSZ] - offset;
    return guest_string(guest, m->elf.base + m->tag[DT_STRTAB] + offset, out, capacity);
}

static int read_dynamic(struct guest *guest, struct module *m)
{
    uint64_t gnu_hash = 0;
    bool terminated = false;
    size_t count = m->elf.dynamic_size / sizeof(Elf64_Dyn);
    if (count > 4096 || !object_range(m, m->elf.dynamic, m->elf.dynamic_size))
        return -ENOEXEC;
    for (size_t i = 0; i < count; i++) {
        Elf64_Dyn entry;
        if (object_read(guest, m, m->elf.dynamic + i * sizeof(entry), &entry, sizeof(entry)))
            return -ENOEXEC;
        uint64_t value = entry.d_un.d_val;
        if (entry.d_tag == DT_NULL) {
            terminated = true;
            break;
        }
        if (entry.d_tag == DT_NEEDED) {
            if (m->dependency_count == DEPENDENCIES)
                return -E2BIG;
            m->needed[m->dependency_count++] = value;
        } else if (entry.d_tag > DT_NULL && entry.d_tag < DT_NUM) {
            m->tag[entry.d_tag] = value;
        } else if (entry.d_tag == DT_GNU_HASH) {
            gnu_hash = value;
        }
        if (entry.d_tag == DT_TEXTREL || entry.d_tag == DT_REL || entry.d_tag == DT_RELR ||
            entry.d_tag == DT_VERNEED || entry.d_tag == DT_VERDEF)
            return -ENOTSUP;
        if (entry.d_tag == DT_SYMBOLIC || (entry.d_tag == DT_FLAGS && (value & DF_SYMBOLIC)))
            m->symbolic = true;
    }
    if (!terminated || !m->tag[DT_STRSZ] ||
        !object_range(m, m->tag[DT_STRTAB], m->tag[DT_STRSZ]) ||
        m->tag[DT_SYMENT] != sizeof(Elf64_Sym) ||
        (m->tag[DT_RELASZ] && m->tag[DT_RELAENT] != sizeof(Elf64_Rela)) ||
        (m->tag[DT_PLTRELSZ] && m->tag[DT_PLTREL] != DT_RELA))
        return -ENOEXEC;
    int error = symbol_count(guest, m, gnu_hash);
    if (!error && m->tag[DT_SONAME])
        error = string_at(guest, m, m->tag[DT_SONAME], m->soname, sizeof(m->soname));
    return error;
}

static int library_from(struct guest *guest, const char *dir, const char *name, char path[XJ_PATH],
                        void **image, size_t *size)
{
    int error = volume_path(dir, name, path);
    if (!error)
        error = volume_image(&guest->volume, path, image, size);
    return error;
}

static int library_image(struct guest *guest, const struct module *from, const char *name,
                         char path[XJ_PATH], void **image, size_t *size)
{
    if (strchr(name, '/'))
        return library_from(guest, guest->cwd, name, path, image, size);
    uint64_t search = from->tag[DT_RUNPATH] ? from->tag[DT_RUNPATH] : from->tag[DT_RPATH];
    if (search) {
        char paths[2 * XJ_PATH];
        int error = string_at(guest, from, search, paths, sizeof(paths));
        if (error)
            return error;
        char origin[XJ_PATH];
        strcpy(origin, from->path);
        char *slash = strrchr(origin, '/');
        slash[slash == origin ? 1 : 0] = 0;
        char *cursor = paths;
        for (char *part; (part = strsep(&cursor, ":")); ) {
            char dir[XJ_PATH];
            const char *relative = part;
            const char *root = guest->cwd;
            if (!strncmp(part, "$ORIGIN", 7) && (part[7] == '/' || !part[7])) {
                root = origin;
                relative = part[7] ? part + 8 : ".";
            }
            if (!*relative)
                continue;
            error = volume_path(root, relative, dir);
            if (!error)
                error = library_from(guest, dir, name, path, image, size);
            if (error != -ENOENT)
                return error;
        }
    }
    int error = library_from(guest, "/system/lib", name, path, image, size);
    if (error != -ENOENT)
        return error;
    extern const unsigned char bundle_xapi[], bundle_xapi_end[];
    extern const unsigned char bundle_native_runtime[], bundle_native_runtime_end[];
    const unsigned char *start, *end;
    if (!strcmp(name, "libxapi.so.1")) {
        start = bundle_xapi;
        end = bundle_xapi_end;
    } else if (!strcmp(name, "libnative-runtime.so.1")) {
        start = bundle_native_runtime;
        end = bundle_native_runtime_end;
    } else {
        return error;
    }
    *size = (uintptr_t)end - (uintptr_t)start;
    *image = malloc(*size);
    if (!*image)
        return -ENOMEM;
    memcpy(*image, start, *size);
    return 0;
}

static int load_dependencies(struct guest *guest)
{
    struct rtld *rtld = guest->rtld;
    for (size_t i = 0; i < rtld->count; i++) {
        struct module *from = &rtld->modules[i];
        for (size_t j = 0; j < from->dependency_count; j++) {
            char name[XJ_NAME];
            int error = string_at(guest, from, from->needed[j], name, sizeof(name));
            if (error || !*name)
                return -ENOEXEC;

            size_t index = 0;
            while (index < rtld->count && strcmp(name, rtld->modules[index].soname))
                index++;
            if (index == rtld->count) {
                char path[XJ_PATH];
                void *image = NULL;
                size_t size = 0;
                error = library_image(guest, from, name, path, &image, &size);
                if (error) {
                    fprintf(stderr, "xj380: %s: %s: %s\n", from->path, name, strerror(-error));
                    return error == -ENOENT ? -ELIBACC : error;
                }
                for (index = 0; index < rtld->count && strcmp(path, rtld->modules[index].path); index++)
                    continue;
                if (index == rtld->count) {
                    if (index == OBJECTS) {
                        free(image);
                        return -E2BIG;
                    }
                    struct module *m = &rtld->modules[index];
                    strcpy(m->path, path);
                    error = elf_map(guest, image, size, true, &m->elf);
                    if (!error)
                        error = read_dynamic(guest, m);
                    if (!error)
                        rtld->count++;
                }
                free(image);
                if (error)
                    return error;
            }
            from->links[j] = index;
        }
    }
    return 0;
}

static int read_symbol(struct guest *guest, const struct module *m, size_t index, Elf64_Sym *sym)
{
    if (index >= m->symbols)
        return -ENOEXEC;
    return object_read(guest, m, m->tag[DT_SYMTAB] + index * sizeof(*sym), sym, sizeof(*sym));
}

static int named_symbol(struct guest *guest, const struct module *m, const char *name, Elf64_Sym *result)
{
    for (size_t i = 1; i < m->symbols; i++) {
        Elf64_Sym sym;
        int error = read_symbol(guest, m, i, &sym);
        if (error)
            return error;
        unsigned binding = ELF64_ST_BIND(sym.st_info), visibility = ELF64_ST_VISIBILITY(sym.st_other);
        if (sym.st_shndx == SHN_UNDEF || (binding != STB_GLOBAL && binding != STB_WEAK) ||
            visibility == STV_HIDDEN || visibility == STV_INTERNAL)
            continue;
        char candidate[XJ_PATH];
        if (!string_at(guest, m, sym.st_name, candidate, sizeof(candidate)) && !strcmp(name, candidate)) {
            *result = sym;
            return 0;
        }
    }
    return -ENOENT;
}

static int symbol_value(const struct module *m, const Elf64_Sym *sym, uint64_t *value)
{
    if (ELF64_ST_TYPE(sym->st_info) == STT_GNU_IFUNC || ELF64_ST_TYPE(sym->st_info) == STT_TLS)
        return -ENOTSUP;
    if (sym->st_shndx == SHN_ABS) {
        *value = sym->st_value;
    } else {
        if (!object_range(m, sym->st_value, 0))
            return -ENOEXEC;
        *value = m->elf.base + sym->st_value;
    }
    return 0;
}

struct resolution {
    const struct module *module;
    Elf64_Sym symbol;
    uint64_t builtin;
};

static int lookup(struct guest *guest, const struct module *from, size_t index, struct resolution *result)
{
    if (!index)
        return 0;
    Elf64_Sym sym;
    int error = read_symbol(guest, from, index, &sym);
    if (error)
        return error;
    unsigned binding = ELF64_ST_BIND(sym.st_info);
    if (sym.st_shndx != SHN_UNDEF &&
        (binding == STB_LOCAL || ELF64_ST_VISIBILITY(sym.st_other) != STV_DEFAULT || from->symbolic)) {
        result->module = from;
        result->symbol = sym;
        return 0;
    }
    char name[XJ_PATH];
    error = string_at(guest, from, sym.st_name, name, sizeof(name));
    if (error)
        return error;
    for (size_t i = 0; i < guest->rtld->count; i++) {
        const struct module *m = &guest->rtld->modules[i];
        Elf64_Sym found;
        error = named_symbol(guest, m, name, &found);
        if (!error) {
            result->module = m;
            result->symbol = found;
            return 0;
        }
        if (error != -ENOENT)
            return error;
    }
    if (!strcmp(name, "__tls_get_addr")) {
        result->builtin = stub(guest->rtld, XJ_TLS_ADDRESS);
        return 0;
    }
    if (!strcmp(name, "__cxa_thread_atexit") || !strcmp(name, "__cxa_thread_atexit_impl")) {
        if (from->elf.abi < 3)
            return -ENOTSUP;
        result->builtin = stub(guest->rtld, XJ_TLS_DESTRUCTOR);
        return 0;
    }
    if (binding == STB_WEAK)
        return 0;
    fprintf(stderr, "xj380: %s: unresolved symbol %s\n", from->path, name);
    return -ELIBBAD;
}

static int tls_relocation(struct guest *guest, const struct module *from, const Elf64_Rela *rela,
                          uint64_t *value)
{
    unsigned type = ELF64_R_TYPE(rela->r_info);
    size_t index = ELF64_R_SYM(rela->r_info);
    struct resolution found = {0};
    int error = lookup(guest, from, index, &found);
    if (error)
        return error;
    if (from->elf.abi < 2)
        return -ENOTSUP;
    if (index && found.module && ELF64_ST_TYPE(found.symbol.st_info) != STT_TLS)
        return -ENOEXEC;
    const struct module *module = index ? found.module : from;
    if (!module) {
        if (type == R_X86_64_TPOFF64)
            return -ENOTSUP;
        *value = 0;
        return 0;
    }
    if (!module->elf.tls_size || found.symbol.st_value >= module->elf.tls_size)
        return -ENOEXEC;
    if (type == R_X86_64_DTPMOD64)
        *value = module - guest->rtld->modules + 1;
    else if (type == R_X86_64_DTPOFF64)
        *value = found.symbol.st_value + rela->r_addend;
    else
        *value = found.symbol.st_value + rela->r_addend - module->tls_offset;
    return 0;
}

static int relocate(struct guest *guest, const struct module *m, uint64_t offset, uint64_t size)
{
    if (!size)
        return 0;
    if (!relocation_table_valid(m, offset, size))
        return -ENOEXEC;
    for (uint64_t i = 0; i < size; i += sizeof(Elf64_Rela)) {
        Elf64_Rela rela;
        int error = object_read(guest, m, offset + i, &rela, sizeof(rela));
        if (error)
            return error;
        if (!object_range(m, rela.r_offset, 8))
            return -ENOEXEC;
        uint64_t value;
        switch (ELF64_R_TYPE(rela.r_info)) {
        case R_X86_64_NONE:
            continue;
        case R_X86_64_RELATIVE:
            value = m->elf.base + rela.r_addend;
            break;
        case R_X86_64_64: case R_X86_64_GLOB_DAT: case R_X86_64_JUMP_SLOT: {
            struct resolution found = {0};
            error = lookup(guest, m, ELF64_R_SYM(rela.r_info), &found);
            value = found.builtin;
            if (!error && found.module)
                error = symbol_value(found.module, &found.symbol, &value);
            if (error)
                return error;
            if (ELF64_R_TYPE(rela.r_info) == R_X86_64_64)
                value += rela.r_addend;
            break;
        }
        case R_X86_64_DTPMOD64: case R_X86_64_DTPOFF64: case R_X86_64_TPOFF64:
            error = tls_relocation(guest, m, &rela, &value);
            if (error)
                return error;
            break;
        default:
            fprintf(stderr, "xj380: %s: unsupported relocation %u\n",
                    m->path, (unsigned)ELF64_R_TYPE(rela.r_info));
            return -ENOTSUP;
        }
        error = guest_write(guest, m->elf.base + rela.r_offset, &value, sizeof(value));
        if (error)
            return error;
    }
    return 0;
}

static int layout_tls(struct rtld *rtld)
{
    rtld->tls_align = 16;
    for (size_t i = 0; i < rtld->count; i++) {
        struct module *m = &rtld->modules[i];
        if (!m->elf.tls_size)
            continue;
        rtld->tls_size = align_up(rtld->tls_size + m->elf.tls_size, m->elf.tls_align);
        if (rtld->tls_size > TLS_LIMIT)
            return -E2BIG;
        m->tls_offset = rtld->tls_size;
        if (m->elf.tls_align > rtld->tls_align)
            rtld->tls_align = m->elf.tls_align;
    }
    return 0;
}

static int snapshot_tls(struct guest *guest, struct module *m)
{
    if (!m->elf.tls_files)
        return 0;
    m->tls_template = malloc(m->elf.tls_files);
    if (!m->tls_template)
        return -ENOMEM;
    return object_read(guest, m, m->elf.tls_addr, m->tls_template, m->elf.tls_files);
}

int rtld_prepare(struct guest *guest, const struct elf_object *main, const char *name)
{
    struct rtld *rtld = calloc(1, sizeof(*rtld));
    if (!rtld)
        return -ENOMEM;
    guest->rtld = rtld;
    rtld->count = 1;
    rtld->modules[0].elf = *main;
    int error = volume_path(guest->cwd, name, rtld->modules[0].path);
    if (!error)
        error = read_dynamic(guest, &rtld->modules[0]);
    if (!error)
        error = load_dependencies(guest);
    if (!error)
        error = layout_tls(rtld);
    if (!error)
        error = install_stubs(guest);
    for (size_t i = 0; !error && i < rtld->count; i++) {
        struct module *m = &rtld->modules[i];
        error = relocate(guest, m, m->tag[DT_RELA], m->tag[DT_RELASZ]);
        if (!error)
            error = relocate(guest, m, m->tag[DT_JMPREL], m->tag[DT_PLTRELSZ]);
        if (!error)
            error = snapshot_tls(guest, m);
        uint64_t start = m->elf.relro_start, size = m->elf.relro_end - start;
        if (!error && size) {
            if (!object_range(m, start, size))
                error = -ENOEXEC;
            else if (ProtectVirtual(guest->cpu->system, m->elf.base + start, size, PROT_READ, false) < 0)
                error = -errno;
        }
    }
    return error;
}

int rtld_thread_pointer(struct guest *guest, uint64_t *mapping, uint64_t *bytes, uint64_t *pointer)
{
    struct rtld *rtld = guest->rtld;
    if (!rtld)
        return -EINVAL;
    uint64_t length = rtld->tls_size + rtld->tls_align + 16;
    uint64_t base = guest_alloc(guest, length, PROT_READ | PROT_WRITE);
    if (!base)
        return -ENOMEM;
    uint64_t fs = align_up(base + rtld->tls_size, rtld->tls_align);
    int error = guest_write(guest, fs, &fs, sizeof(fs));
    for (size_t i = 0; !error && i < rtld->count; i++) {
        const struct module *m = &rtld->modules[i];
        if (m->elf.tls_files)
            error = guest_write(guest, fs - m->tls_offset, m->tls_template, m->elf.tls_files);
    }
    if (error) {
        guest_release(guest, base, length);
        return error;
    }
    *mapping = base;
    *bytes = length;
    *pointer = fs;
    return 0;
}

int64_t rtld_tls_address(struct guest *guest, uint64_t index)
{
    uint64_t pair[2];
    if (!guest->rtld || guest_read(guest, pair, index, sizeof(pair)) ||
        !pair[0] || pair[0] > guest->rtld->count)
        return 0;
    const struct module *m = &guest->rtld->modules[pair[0] - 1];
    uint64_t fs = guest->cpu->fs.base;
    if (pair[1] >= m->elf.tls_size || fs < m->tls_offset)
        return 0;
    return fs - m->tls_offset + pair[1];
}

uint64_t rtld_thread_return(struct guest *guest)
{
    return stub(guest->rtld, XJ_THREAD_RETURN);
}

static int invoke(struct guest *guest, uint64_t address, const uint64_t args[6])
{
    if (!address || address == UINT64_MAX)
        return 0;
    int error = guest_check(guest, address, 1, PROT_EXEC);
    if (!error)
        guest_call(guest, address, args);
    return error;
}

static int invoke_array(struct guest *guest, const struct module *m, int table, int table_size,
                        const uint64_t args[6], bool reverse)
{
    uint64_t size = m->tag[table_size], offset = m->tag[table];
    if (!size)
        return 0;
    if (size % 8 || size / 8 > TABLE_ENTRIES || !object_range(m, offset, size))
        return -ENOEXEC;
    for (uint64_t i = 0; i < size; i += 8) {
        uint64_t address;
        int error = object_read(guest, m, offset + (reverse ? size - i - 8 : i), &address, 8);
        if (!error)
            error = invoke(guest, address, args);
        if (error)
            return error;
    }
    return 0;
}

static int initialize(struct guest *guest, size_t index, const uint64_t args[6])
{
    struct rtld *rtld = guest->rtld;
    struct module *m = &rtld->modules[index];
    if (m->initialization)
        return 0;
    m->initialization = 1;
    int error = 0;
    for (size_t i = 0; !error && i < m->dependency_count; i++)
        error = initialize(guest, m->links[i], args);
    if (!error && m->tag[DT_INIT])
        error = invoke(guest, m->elf.base + m->tag[DT_INIT], args);
    if (!error)
        error = invoke_array(guest, m, DT_INIT_ARRAY, DT_INIT_ARRAYSZ, args, false);
    if (!error)
        rtld->order[rtld->initialized++] = index;
    return error;
}

int rtld_start(struct guest *guest, const uint64_t args[6])
{
    struct rtld *rtld = guest->rtld;
    uint64_t mapping, bytes, pointer;
    int error = rtld_thread_pointer(guest, &mapping, &bytes, &pointer);
    if (!error)
        guest->cpu->fs.base = pointer;
    uint64_t finalizer = stub(rtld, XJ_RTLD_FINI);
    for (size_t i = 0; !error && i < rtld->count; i++) {
        struct module *m = &rtld->modules[i];
        if (strcmp(m->soname, "libxapi.so.1"))
            continue;
        Elf64_Sym sym;
        uint64_t bootstrap;
        error = named_symbol(guest, m, "__xapi_rtld_init_v1", &sym);
        if (!error)
            error = symbol_value(m, &sym, &bootstrap);
        if (!error) {
            const uint64_t init[6] = {args[0], args[1], args[2], finalizer, 0, 0};
            error = invoke(guest, bootstrap, init);
        }
        break;
    }
    if (!error)
        error = invoke_array(guest, &rtld->modules[0], DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, args, false);
    if (!error)
        error = initialize(guest, 0, args);
    if (!error)
        Put64(guest->cpu->dx, finalizer);
    return error;
}

int64_t rtld_finish(struct guest *guest)
{
    struct rtld *rtld = guest->rtld;
    if (!rtld || rtld->finished)
        return 0;
    rtld->finished = true;
    thread_destruct(guest);
    const uint64_t args[6] = {0};
    while (rtld->initialized) {
        const struct module *m = &rtld->modules[rtld->order[--rtld->initialized]];
        int error = invoke_array(guest, m, DT_FINI_ARRAY, DT_FINI_ARRAYSZ, args, true);
        if (!error && m->tag[DT_FINI])
            error = invoke(guest, m->elf.base + m->tag[DT_FINI], args);
        if (error)
            return error;
    }
    thread_destruct(guest);
    return 0;
}

void rtld_close(struct guest *guest)
{
    if (!guest->rtld)
        return;
    for (size_t i = 0; i < guest->rtld->count; i++)
        free(guest->rtld->modules[i].tls_template);
    free(guest->rtld);
    guest->rtld = NULL;
}
