// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_ENVIRONMENT_H
#define XJ380LAYER_ENVIRONMENT_H

#include <stdint.h>

struct guest;

int env_name_length(const char *entry);
char *const *environment_values(const struct guest *);
int environment_start(struct guest *, char *const overrides[], char ***launch);
void environment_close(struct guest *);
int64_t environment_call(struct guest *, const uint64_t args[6]);

#endif
