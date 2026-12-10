// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_GUEST_H
#define XJ380LAYER_GUEST_H

#include <stddef.h>
#include <stdint.h>

struct Machine;

enum {
    XJ_PAGE = 4096,
    XJ_IMAGE_LIMIT = 128 * 1024 * 1024,
    XJ_VECTOR_LIMIT = 4096,
};

#define XJ_ADDRESS_LIMIT UINT64_C(0x800000000000)

struct guest {
    struct Machine *cpu;
    int status;
    int trace;
};

int file_image(const char *path, void **image, size_t *size);
int guest_execute(const void *image, size_t size, char *const argv[], char *const env[]);
int guest_load(struct guest *guest, const void *image, size_t size,
               char *const argv[], char *const env[]);
int guest_read(struct guest *guest, void *out, uint64_t address, size_t size);
int guest_write(struct guest *guest, uint64_t address, const void *data, size_t size);
int guest_string(struct guest *guest, uint64_t address, char *out, size_t size);
_Noreturn void guest_exit(struct guest *guest, int status);

#endif
