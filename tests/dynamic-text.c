// SPDX-License-Identifier: Apache-2.0
#include "../src/xapi_text.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

int64_t xapi_CreateWindow(uint64_t *, const void *);
int64_t xapi_GetTextMetrics(const struct text_style *, const char *, struct text_metrics *);
int64_t xapi_GetTextPosition(const struct text_style *, const char *, uint32_t, int32_t *);
int64_t xapi_DrawTextBaseline(uint64_t, int32_t, int32_t, const char *, const struct text_style *,
                             uint32_t, const struct text_rect *);
int64_t xapi_DrawTextBoldl(uint64_t, int32_t, int32_t, const char *, uint32_t, uint32_t, uint32_t *);
int64_t xapi_CalcTextWidthBold(const char *, uint32_t);
int64_t xapi_CalcTextWidthLight(const char *, uint32_t);
int64_t xapi_ReadBuffer(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, void *);

static int test_text(void)
{
    const struct text_style style = {.font = TEXT_BOLD, .pixels = 20, .anchor = TEXT_BASELINE};
    const char *sample = "Aé";
    struct text_metrics metrics;
    if (xapi_GetTextMetrics(&style, NULL, &metrics) || metrics.size != sizeof(metrics) ||
        metrics.version != 1 || metrics.ascent <= 0 || metrics.height < metrics.ascent ||
        xapi_GetTextMetrics(&style, sample, &metrics) || metrics.glyphs != 2 ||
        metrics.advance <= 0 || metrics.top >= 0)
        return 1;
    int32_t first, end;
    if (xapi_GetTextPosition(&style, sample, 1, &first) || first <= 0 ||
        xapi_GetTextPosition(&style, sample, 3, &end) || end != metrics.advance || end <= first ||
        xapi_GetTextPosition(&style, sample, 2, &end) != -EINVAL)
        return 2;

    const struct {
        uint32_t width, height;
        uint64_t title;
        uint8_t flags;
    } description = {64, 48, (uintptr_t)"Text ABI test", 0};
    uint64_t window;
    if (xapi_CreateWindow(&window, &description))
        return 3;
    const struct text_rect clip = {0, 0, 18, 24};
    uint8_t before[48][64][3], after[48][64][3];
    if (xapi_ReadBuffer(window, 0, 0, 64, 48, before) ||
        xapi_DrawTextBaseline(window, 4, 18, "MMMM", &style, 0xff0000ff, &clip) ||
        xapi_ReadBuffer(window, 0, 0, 64, 48, after))
        return 4;
    unsigned painted = 0;
    for (unsigned y = 0; y < 48; y++) {
        for (unsigned x = 0; x < 64; x++) {
            if (!memcmp(before[y][x], after[y][x], 3))
                continue;
            if (x >= 18 || y >= 18 || after[y][x][0] <= after[y][x][1])
                return 5;
            painted++;
        }
    }
    uint32_t width;
    if (!painted || xapi_DrawTextBoldl(window, 0, 24, sample, 20, 0xff, &width) ||
        width != metrics.advance || xapi_CalcTextWidthBold(sample, 20) != width ||
        xapi_CalcTextWidthLight(sample, 20) <= 0)
        return 6;

    struct xapi_ttf font = {0};
    struct xapi_ttf stale;
    const struct text_style specified = {
        .font = TEXT_SPECIFY, .pixels = 20, .anchor = TEXT_BASELINE,
    };
    if (xapi_GetTextMetricsSpecify(&font, &specified, sample, &metrics) != -EBADF)
        return 7;
    if (xapi_LoadTextSpecify("not-a-font.ttf", &font) != -ENOENT || font.handle ||
        xapi_LoadTextSpecify("XJ380L.ttf", &font) || font.size != sizeof(font) ||
        font.version != 1 || !font.handle || font.font != 2 || !font.file_size)
        return 8;
    struct text_metrics specified_metrics;
    int32_t position;
    if (xapi_GetTextMetricsSpecify(&font, &specified, sample, &specified_metrics) ||
        specified_metrics.glyphs != 2 || specified_metrics.advance <= 0 ||
        xapi_GetTextPositionSpecify(&font, &specified, sample, 3, &position) ||
        position != specified_metrics.advance ||
        xapi_CalcTextWidthSpecify(sample, 20, &font) != specified_metrics.advance)
        return 9;
    if (xapi_ReadBuffer(window, 0, 0, 64, 48, before) ||
        xapi_DrawTextSpecifyl(window, 0, 44, sample, 20, 0xff0000ff, &font, &width) ||
        width != (uint32_t)specified_metrics.advance ||
        xapi_ReadBuffer(window, 0, 0, 64, 48, after))
        return 10;
    painted = 0;
    for (unsigned y = 24; y < 48; y++)
        for (unsigned x = 0; x < 64; x++)
            painted += memcmp(before[y][x], after[y][x], 3) != 0;
    if (!painted)
        return 11;
    stale = font;
    if (xapi_UninstallTextSpecify(&font) || font.handle || font.file_size ||
        xapi_GetTextMetricsSpecify(&stale, &specified, sample, &specified_metrics) != -EBADF ||
        xapi_UninstallTextSpecify(&stale) != -EBADF)
        return 12;
    if (xapi_LoadTextSpecify("XJ380L.ttf", &font) ||
        xapi_GetTextMetricsSpecify(&font, &specified, sample, &specified_metrics) ||
        xapi_UninstallTextSpecify(&font))
        return 13;
    return 0;
}

__attribute__((force_align_arg_pointer))
void _start(void)
{
    _exit(test_text());
}
