// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_CLIPBOARD_H
#define XJ380LAYER_CLIPBOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct guest;

enum {
    CLIP_TEXT = 1,
    CLIP_IMAGE = 2,
    CLIP_FILES = 3,
    CLIP_TEXT_LIMIT = 1024 * 1024,
};

int64_t clipboard_call(struct guest *, const uint64_t args[6]);
int64_t clipboard_set_text(struct guest *, const char *, size_t);
int64_t clipboard_read_value(struct guest *, uint64_t id, unsigned format, const char **data);
int64_t clipboard_request(struct guest *, uint64_t window, uint64_t control, uint32_t formats);
int64_t clipboard_text_request(struct guest *, uint64_t window, uint64_t control, const char *, size_t);
int64_t clipboard_edit_request(struct guest *, uint64_t window, uint64_t control);
void clipboard_cancel_window(struct guest *, uint64_t window);
void clipboard_close(struct guest *, bool fork_child);

#endif
