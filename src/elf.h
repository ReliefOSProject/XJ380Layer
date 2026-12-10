// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_ELF_H
#define XJ380LAYER_ELF_H

#include <elf.h>
#include "guest.h"

#define XJ_RTLD_FINI UINT64_C(0xfffff000)

struct elf_object {
    uint64_t base, first, last, entry;
    uint64_t dynamic, dynamic_size;
    uint64_t relro_start, relro_end;
    unsigned abi;
};

int elf_map(struct guest *, const void *, size_t, bool library, struct elf_object *);
int rtld_prepare(struct guest *, const struct elf_object *, const char *name);
int rtld_start(struct guest *, const uint64_t args[6]);
int64_t rtld_finish(struct guest *);
void rtld_close(struct guest *);

#endif
