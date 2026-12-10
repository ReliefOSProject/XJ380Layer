// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_ELF_H
#define XJ380LAYER_ELF_H

#include <elf.h>
#include "guest.h"

#define XJ_RTLD_FINI UINT64_C(0xfffff000)
#define XJ_TLS_ADDRESS UINT64_C(0xfffff001)
#define XJ_TLS_DESTRUCTOR UINT64_C(0xfffff002)
#define XJ_THREAD_CREATE UINT64_C(0xfffff003)
#define XJ_THREAD_JOIN UINT64_C(0xfffff004)
#define XJ_THREAD_RETURN UINT64_C(0xfffff005)

struct elf_object {
    uint64_t base, first, last, entry;
    uint64_t dynamic, dynamic_size;
    uint64_t relro_start, relro_end;
    uint64_t tls_addr, tls_files, tls_size, tls_align;
    unsigned abi;
};

int elf_map(struct guest *, const void *, size_t, bool library, struct elf_object *);
int rtld_prepare(struct guest *, const struct elf_object *, const char *name);
int rtld_start(struct guest *, const uint64_t args[6]);
int64_t rtld_finish(struct guest *);
int rtld_thread_pointer(struct guest *, uint64_t *mapping, uint64_t *bytes, uint64_t *pointer);
int64_t rtld_tls_address(struct guest *, uint64_t index);
uint64_t rtld_thread_return(struct guest *);
void rtld_close(struct guest *);

#endif
