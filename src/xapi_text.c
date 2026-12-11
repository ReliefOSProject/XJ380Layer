// SPDX-License-Identifier: Apache-2.0
#include "xapi_text.h"

#include <errno.h>
#include <stddef.h>
#include <stdbool.h>

uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static int64_t text_call(const struct text_request *request)
{
    return enter_syscall(TEXT_LAYOUT_SYSCALL, (uintptr_t)request, 0, 0, 0, 0, 0);
}

static bool font_is_valid(const struct xapi_ttf *font)
{
    return font && font->size == sizeof(*font) && font->version == 1 && font->handle &&
           !font->reserved;
}

static int64_t selected_text_call(const struct text_request *request, const struct xapi_ttf *font)
{
    if (!font)
        return text_call(request);
    if (!font_is_valid(font))
        return -EBADF;
    struct text_request_font extended = {
        .base = *request,
        .font_handle = font->handle,
    };
    extended.base.size = sizeof(extended);
    extended.base.version = TEXT_LAYOUT_VERSION_FONT;
    extended.base.style.font = TEXT_SPECIFY;
    return enter_syscall(TEXT_LAYOUT_SYSCALL, (uintptr_t)&extended, 0, 0, 0, 0, 0);
}

int64_t xapi_GetTextMetrics(const struct text_style *style, const char *text, struct text_metrics *metrics)
{
    if (!style || !metrics)
        return -EINVAL;
    const struct text_request request = {
        .size = sizeof(request), .version = TEXT_LAYOUT_VERSION,
        .operation = text ? TEXT_MEASURE : TEXT_FONT_METRICS,
        .text = (uintptr_t)text, .result = (uintptr_t)metrics, .style = *style,
    };
    return text_call(&request);
}

int64_t xapi_GetTextPosition(const struct text_style *style, const char *text, uint32_t offset, int32_t *x)
{
    if (!style || !text || !x)
        return -EINVAL;
    struct text_metrics metrics;
    const struct text_request request = {
        .size = sizeof(request), .version = TEXT_LAYOUT_VERSION, .operation = TEXT_CARET,
        .text = (uintptr_t)text, .result = (uintptr_t)&metrics, .style = *style, .offset = offset,
    };
    int64_t result = text_call(&request);
    *x = result ? 0 : metrics.advance;
    return result;
}

static int64_t draw_text(uint64_t handle, int32_t x, int32_t y, const char *text,
                         const struct text_style *style, uint32_t rgba, const struct text_rect *clip,
                         struct text_metrics *metrics)
{
    if (!style || !text)
        return -EINVAL;
    struct text_request request = {
        .size = sizeof(request), .version = TEXT_LAYOUT_VERSION, .operation = TEXT_DRAW,
        .flags = style->anchor == TEXT_REFERENCE ? TEXT_INK_LEFT : 0,
        .handle = handle, .text = (uintptr_t)text, .result = (uintptr_t)metrics,
        .style = *style, .x = x, .y = y, .rgb = (rgba >> 8) | (rgba << 24),
    };
    if (clip) {
        request.flags |= TEXT_CLIP;
        request.clip = *clip;
    }
    return text_call(&request);
}

int64_t xapi_DrawTextEx(uint64_t handle, int32_t x, int32_t y, const char *text,
                       const struct text_style *style, uint32_t rgba, const struct text_rect *clip)
{
    return draw_text(handle, x, y, text, style, rgba, clip, NULL);
}

int64_t xapi_DrawTextBaseline(uint64_t handle, int32_t x, int32_t y, const char *text,
                             const struct text_style *style, uint32_t rgba, const struct text_rect *clip)
{
    if (!style)
        return -EINVAL;
    struct text_style baseline = *style;
    baseline.anchor = TEXT_BASELINE;
    return xapi_DrawTextEx(handle, x, y, text, &baseline, rgba, clip);
}

static int64_t draw_weight(uint64_t handle, int32_t x, int32_t y, const char *text, uint32_t pixels,
                           uint32_t rgba, unsigned font, struct text_metrics *metrics)
{
    const struct text_style style = {.font = font, .pixels = pixels, .anchor = TEXT_LINE_TOP};
    return draw_text(handle, x, y, text, &style, rgba, NULL, metrics);
}

int64_t xapi_DrawTextLight(uint64_t handle, int32_t x, int32_t y, const char *text,
                          uint32_t pixels, uint32_t rgba)
{
    return draw_weight(handle, x, y, text, pixels, rgba, TEXT_LIGHT, NULL);
}

int64_t xapi_DrawTextBold(uint64_t handle, int32_t x, int32_t y, const char *text,
                         uint32_t pixels, uint32_t rgba)
{
    return draw_weight(handle, x, y, text, pixels, rgba, TEXT_BOLD, NULL);
}

static int64_t draw_width(uint64_t handle, int32_t x, int32_t y, const char *text, uint32_t pixels,
                          uint32_t rgba, unsigned font, uint32_t *width)
{
    if (!width)
        return -EINVAL;
    struct text_metrics metrics;
    int64_t result = draw_weight(handle, x, y, text, pixels, rgba, font, &metrics);
    *width = result ? 0 : (uint32_t)metrics.advance;
    return result;
}

int64_t xapi_DrawTextLightl(uint64_t handle, int32_t x, int32_t y, const char *text,
                           uint32_t pixels, uint32_t rgba, uint32_t *width)
{
    return draw_width(handle, x, y, text, pixels, rgba, TEXT_LIGHT, width);
}

int64_t xapi_DrawTextBoldl(uint64_t handle, int32_t x, int32_t y, const char *text,
                          uint32_t pixels, uint32_t rgba, uint32_t *width)
{
    return draw_width(handle, x, y, text, pixels, rgba, TEXT_BOLD, width);
}

static int64_t text_width(const char *text, uint32_t pixels, unsigned font)
{
    if (!text)
        return -EINVAL;
    const struct text_style style = {.font = font, .pixels = pixels, .anchor = TEXT_LINE_TOP};
    struct text_metrics metrics;
    int64_t result = xapi_GetTextMetrics(&style, text, &metrics);
    return result ? result : metrics.advance;
}

int64_t xapi_CalcTextWidthLight(const char *text, uint32_t pixels)
{
    return text_width(text, pixels, TEXT_LIGHT);
}

int64_t xapi_CalcTextWidthBold(const char *text, uint32_t pixels)
{
    return text_width(text, pixels, TEXT_BOLD);
}

void xapi_DrawTextTop(uint64_t handle, int32_t x, int32_t y, const char *text, uint32_t pixels, uint32_t rgba)
{
    const struct text_style style = {.font = TEXT_UI, .pixels = pixels};
    xapi_DrawTextEx(handle, x, y, text, &style, rgba, NULL);
}

void xapi_DrawMonoTextTop(uint64_t handle, int32_t x, int32_t y, const char *text, uint32_t rgba)
{
    const struct text_style style = {.font = TEXT_MONO, .pixels = 10};
    xapi_DrawTextEx(handle, x, y, text, &style, rgba, NULL);
}

void xapi_DrawTextInRect(uint64_t handle, int32_t x, int32_t y, int32_t width, int32_t height,
                        const char *text, uint32_t pixels, uint32_t rgba)
{
    if (!text || width <= 0 || height <= 0)
        return;
    const struct text_style style = {.font = TEXT_UI, .pixels = pixels};
    struct text_metrics metrics;
    if (xapi_GetTextMetrics(&style, text, &metrics))
        return;
    int64_t center_x = x + ((int64_t)width - (metrics.right - metrics.left)) / 2;
    int64_t center_y = y + ((int64_t)height - (metrics.bottom - metrics.top)) / 2 - metrics.top;
    if (center_x < INT32_MIN || center_x > INT32_MAX || center_y < INT32_MIN || center_y > INT32_MAX)
        return;
    const struct text_rect clip = {x, y, width, height};
    xapi_DrawTextEx(handle, center_x, center_y, text, &style, rgba, &clip);
}

int64_t xapi_LoadTextSpecify(const char *name, struct xapi_ttf *font)
{
    if (!name || !font)
        return -EINVAL;
    const struct text_request_font request = {
        .base = {
            .size = sizeof(request), .version = TEXT_LAYOUT_VERSION_FONT,
            .operation = TEXT_LOAD_FONT, .text = (uintptr_t)name, .result = (uintptr_t)font,
        },
    };
    return enter_syscall(TEXT_LAYOUT_SYSCALL, (uintptr_t)&request, 0, 0, 0, 0, 0);
}

int64_t xapi_UninstallTextSpecify(struct xapi_ttf *font)
{
    if (!font)
        return -EINVAL;
    const struct text_request_font request = {
        .base = {
            .size = sizeof(request), .version = TEXT_LAYOUT_VERSION_FONT,
            .operation = TEXT_UNLOAD_FONT, .result = (uintptr_t)font,
        },
    };
    return enter_syscall(TEXT_LAYOUT_SYSCALL, (uintptr_t)&request, 0, 0, 0, 0, 0);
}

int64_t xapi_GetTextMetricsSpecify(const struct xapi_ttf *font, const struct text_style *style,
                                   const char *text, struct text_metrics *metrics)
{
    if (!font || !style || !metrics)
        return -EINVAL;
    const struct text_request request = {
        .size = sizeof(request), .version = TEXT_LAYOUT_VERSION,
        .operation = text ? TEXT_MEASURE : TEXT_FONT_METRICS,
        .text = (uintptr_t)text, .result = (uintptr_t)metrics, .style = *style,
    };
    return selected_text_call(&request, font);
}

int64_t xapi_GetTextPositionSpecify(const struct xapi_ttf *font, const struct text_style *style,
                                    const char *text, uint32_t offset, int32_t *x)
{
    if (!font || !style || !text || !x)
        return -EINVAL;
    struct text_metrics metrics;
    const struct text_request request = {
        .size = sizeof(request), .version = TEXT_LAYOUT_VERSION, .operation = TEXT_CARET,
        .text = (uintptr_t)text, .result = (uintptr_t)&metrics, .style = *style, .offset = offset,
    };
    int64_t result = selected_text_call(&request, font);
    *x = result ? 0 : metrics.advance;
    return result;
}

static int64_t draw_selected(uint64_t handle, int32_t x, int32_t y, const char *text,
                             const struct text_style *style, uint32_t rgba,
                             const struct text_rect *clip, const struct xapi_ttf *font,
                             struct text_metrics *metrics)
{
    if (!font || !style || !text)
        return -EINVAL;
    struct text_request request = {
        .size = sizeof(request), .version = TEXT_LAYOUT_VERSION, .operation = TEXT_DRAW,
        .flags = style->anchor == TEXT_REFERENCE ? TEXT_INK_LEFT : 0,
        .handle = handle, .text = (uintptr_t)text, .result = (uintptr_t)metrics,
        .style = *style, .x = x, .y = y, .rgb = (rgba >> 8) | (rgba << 24),
    };
    if (clip) {
        request.flags |= TEXT_CLIP;
        request.clip = *clip;
    }
    return selected_text_call(&request, font);
}

int64_t xapi_DrawTextSpecify(uint64_t handle, int32_t x, int32_t y, const char *text,
                             uint32_t pixels, uint32_t rgba, const struct xapi_ttf *font)
{
    const struct text_style style = {.font = TEXT_SPECIFY, .pixels = pixels,
                                     .anchor = TEXT_LINE_TOP};
    return draw_selected(handle, x, y, text, &style, rgba, NULL, font, NULL);
}

int64_t xapi_DrawTextSpecifyl(uint64_t handle, int32_t x, int32_t y, const char *text,
                              uint32_t pixels, uint32_t rgba, const struct xapi_ttf *font,
                              uint32_t *width)
{
    if (!width)
        return -EINVAL;
    const struct text_style style = {.font = TEXT_SPECIFY, .pixels = pixels,
                                     .anchor = TEXT_LINE_TOP};
    struct text_metrics metrics;
    int64_t result = draw_selected(handle, x, y, text, &style, rgba, NULL, font, &metrics);
    *width = result ? 0 : (uint32_t)metrics.advance;
    return result;
}

int64_t xapi_DrawTextSpecifyEx(uint64_t handle, int32_t x, int32_t y, const char *text,
                               const struct xapi_ttf *font, const struct text_style *style,
                               uint32_t rgba, const struct text_rect *clip)
{
    return draw_selected(handle, x, y, text, style, rgba, clip, font, NULL);
}

int64_t xapi_CalcTextWidthSpecify(const char *text, uint32_t pixels, const struct xapi_ttf *font)
{
    if (!font || !text)
        return -EINVAL;
    const struct text_style style = {.font = TEXT_SPECIFY, .pixels = pixels,
                                     .anchor = TEXT_LINE_TOP};
    struct text_metrics metrics;
    int64_t result = xapi_GetTextMetricsSpecify(font, &style, text, &metrics);
    return result ? result : metrics.advance;
}
