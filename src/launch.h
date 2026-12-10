// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_LAUNCH_H
#define XJ380LAYER_LAUNCH_H

#define XJ_FILE_MANAGER "/apps/system/fmanager/fmanager.elf"
#define XJ_TERMINAL "/apps/system/shell/shell.elf"

#ifndef __cplusplus
#include "guest.h"

int launch_program(bool in_volume, char *const argv[], char *const overrides[],
                   const struct run_options *options);
int launch_batch(const char *path);
int exchange_file(bool importing, const char *from, const char *to);
#endif

#endif
