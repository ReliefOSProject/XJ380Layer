// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_PAINT_ABI_H
#define XJ380LAYER_PAINT_ABI_H

#include <stdint.h>

enum {
    PAINT_BITMAP_OVER = 4,
    PAINT_SAVE_CHECKPOINT,
    PAINT_RESTORE_CHECKPOINT,
    PAINT_SAVE_WALLPAPER,
    PAINT_RESTORE_WALLPAPER,
    PAINT_RESTORE_OPAQUE_WALLPAPER,
    PAINT_BITMAP_LIMIT = 4 * 1024 * 1024,
    PAINT_CHECKBOX = 6,
    PAINT_CHECKBOX_SIZE = 18,
};

struct paint_control {
    uint64_t key, native_id;
    uint32_t type, flags;
    int32_t x, y, width, height, value, extent;
    char text[256];
};

struct paint_rect {
    int32_t x, y;
    uint32_t width, height;
};

struct paint_bitmap {
    uint32_t size, reserved;
    struct paint_rect rect;
    uint64_t pixels;
};

_Static_assert(sizeof(struct paint_bitmap) == 32, "XJ380 bitmap ABI");
_Static_assert(sizeof(struct paint_rect) == 16, "XJ380 paint rectangle ABI");
_Static_assert(sizeof(struct paint_control) == 304, "XJ380 paint control ABI");

#endif
