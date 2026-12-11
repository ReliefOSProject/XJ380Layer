// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_XAPI_TEXT_H
#define XJ380LAYER_XAPI_TEXT_H

#include <stdint.h>

enum { TEXT_LAYOUT_SYSCALL = 7504, TEXT_LAYOUT_VERSION = 1 };
enum { TEXT_FONT_METRICS, TEXT_MEASURE, TEXT_DRAW, TEXT_CARET };
enum { TEXT_UI, TEXT_MONO, TEXT_LIGHT, TEXT_BOLD };
enum { TEXT_NATIVE_SIZE, TEXT_EM_PIXELS };
enum { TEXT_REFERENCE, TEXT_BASELINE, TEXT_LINE_TOP };
enum { TEXT_CLIP = 1, TEXT_INK_LEFT = 2 };

struct text_style {
    uint32_t font, pixels, unit, anchor, reference, reserved;
};

struct text_rect {
    int32_t x, y, width, height;
};

struct text_request {
    uint32_t size, version, operation, flags;
    uint64_t handle, text, result;
    struct text_style style;
    int32_t x, y;
    struct text_rect clip;
    uint32_t rgb, offset;
};

struct text_metrics {
    uint32_t size, version;
    int32_t ascent, descent, gap, height, ref_top, ref_bottom, xheight, chwidth;
    int32_t advance, left, top, right, bottom;
    uint32_t glyphs;
};

_Static_assert(sizeof(struct text_request) == 96, "XAPI text request size");
_Static_assert(sizeof(struct text_metrics) == 64, "XAPI text metrics size");

#endif
