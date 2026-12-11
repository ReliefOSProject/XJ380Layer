// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_XAPI_TEXT_H
#define XJ380LAYER_XAPI_TEXT_H

#include <stdint.h>

enum { TEXT_LAYOUT_SYSCALL = 7504, TEXT_LAYOUT_VERSION = 1, TEXT_LAYOUT_VERSION_FONT = 2 };
enum { TEXT_FONT_METRICS, TEXT_MEASURE, TEXT_DRAW, TEXT_CARET, TEXT_LOAD_FONT, TEXT_UNLOAD_FONT };
enum { TEXT_UI, TEXT_MONO, TEXT_LIGHT, TEXT_BOLD, TEXT_SPECIFY };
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

struct text_request_font {
    struct text_request base;
    uint64_t font_handle;
};

struct xapi_ttf {
    uint32_t size, version;
    uint64_t handle;
    uint32_t font, reserved;
    uint64_t file_size;
};

struct text_metrics {
    uint32_t size, version;
    int32_t ascent, descent, gap, height, ref_top, ref_bottom, xheight, chwidth;
    int32_t advance, left, top, right, bottom;
    uint32_t glyphs;
};

_Static_assert(sizeof(struct text_request) == 96, "XAPI text request size");
_Static_assert(sizeof(struct text_request_font) == 104, "XAPI font request size");
_Static_assert(sizeof(struct text_metrics) == 64, "XAPI text metrics size");
_Static_assert(sizeof(struct xapi_ttf) == 32, "XAPI font handle size");

int64_t xapi_LoadTextSpecify(const char *, struct xapi_ttf *);
int64_t xapi_UninstallTextSpecify(struct xapi_ttf *);
int64_t xapi_DrawTextSpecify(uint64_t, int32_t, int32_t, const char *, uint32_t, uint32_t,
                             const struct xapi_ttf *);
int64_t xapi_DrawTextSpecifyl(uint64_t, int32_t, int32_t, const char *, uint32_t, uint32_t,
                              const struct xapi_ttf *, uint32_t *);
int64_t xapi_DrawTextSpecifyEx(uint64_t, int32_t, int32_t, const char *, const struct xapi_ttf *,
                               const struct text_style *, uint32_t, const struct text_rect *);
int64_t xapi_GetTextMetricsSpecify(const struct xapi_ttf *, const struct text_style *, const char *,
                                   struct text_metrics *);
int64_t xapi_GetTextPositionSpecify(const struct xapi_ttf *, const struct text_style *, const char *,
                                    uint32_t, int32_t *);
int64_t xapi_CalcTextWidthSpecify(const char *, uint32_t, const struct xapi_ttf *);

#endif
