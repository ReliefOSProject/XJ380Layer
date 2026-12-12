// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>

#include "../src/paint_abi.h"

extern int64_t xapi_CreateWindow(uint64_t *, const void *);
extern void xapi_DrawRect(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool);
extern int64_t xapi_ReadBuffer(uint64_t, int32_t, int32_t, uint32_t, uint32_t, uint8_t *);
extern int64_t xapi_BeginPaint(uint64_t, uint32_t, uint32_t);
extern int64_t xapi_EndPaint(uint64_t, uint64_t);
extern void xapi_CancelPaint(uint64_t, uint64_t);
extern int64_t xapi_PaintBitmapOver(uint64_t, uint64_t, int32_t, int32_t, uint32_t, uint32_t, const void *);
extern int64_t xapi_SavePaintCheckpoint(uint64_t, uint64_t);
extern int64_t xapi_RestorePaintCheckpoint(uint64_t, uint64_t, int32_t, int32_t, uint32_t, uint32_t);
extern int64_t xapi_SavePaintWallpaper(uint64_t, uint64_t);
extern int64_t xapi_RestorePaintWallpaper(uint64_t, uint64_t, int32_t, int32_t, uint32_t, uint32_t, bool);
extern int64_t xapi_PaintControls(uint64_t, uint64_t, void *, uint32_t);
extern void xapi_DrawCheckbox(uint64_t);
extern int xapi_GetCheckbox(uint64_t);

static int pixel(uint64_t window, int x, int y)
{
    uint8_t rgb[3];
    int64_t error = xapi_ReadBuffer(window, x, y, 1, 1, rgb);
    return error ? (int)error : (rgb[0] << 16) | (rgb[1] << 8) | rgb[2];
}

static int check_paint(void)
{
    const struct {
        uint32_t width, height;
        uintptr_t title;
        uint8_t flags;
    } window_args = {64, 48, (uintptr_t)"Paint checkpoint", 0};
    uint64_t window;
    if (xapi_CreateWindow(&window, &window_args))
        return 1;
    int64_t paint = xapi_BeginPaint(window, 64, 48);
    if (paint < 0 || xapi_RestorePaintCheckpoint(window, paint, 1, 2, 1, 1) != -ENODATA)
        return 2;
    xapi_DrawRect(paint, 0, 0, 63, 47, 0, true);
    if (xapi_SavePaintCheckpoint(window, paint) || xapi_SavePaintCheckpoint(window, paint) != -EBUSY ||
        xapi_RestorePaintCheckpoint(window, paint, 1, 2, 1, 1) != -ENODATA)
        return 3;
    uint8_t pixels[] = {255, 0, 0, 128, 0, 255, 0, 255, 0, 0, 255, 0};
    if (xapi_PaintBitmapOver(window, paint, 1, 2, 3, 1, NULL) != -EFAULT ||
        xapi_PaintBitmapOver(window, paint, -1, 2, 3, 1, pixels) != -ERANGE ||
        xapi_PaintBitmapOver(window, paint, 1, 2, 3, 1, pixels))
        return 4;
    pixels[0] = 0;
    if (xapi_SavePaintWallpaper(window, paint))
        return 5;
    xapi_DrawRect(paint, 1, 2, 3, 2, 0xffffff, true);
    if (xapi_RestorePaintWallpaper(window, paint, 1, 2, 3, 1, true) ||
        xapi_EndPaint(window, paint) ||
        pixel(window, 1, 2) != 0x800000 || pixel(window, 2, 2) != 0x00ff00 || pixel(window, 3, 2))
        return 6;

    paint = xapi_BeginPaint(window, 64, 48);
    if (paint < 0 || xapi_SavePaintCheckpoint(window, paint))
        return 7;
    xapi_CancelPaint(window, paint);

    paint = xapi_BeginPaint(window, 64, 48);
    if (paint < 0 || xapi_RestorePaintCheckpoint(window, paint, 63, 47, 2, 1) != -ERANGE ||
        xapi_RestorePaintCheckpoint(window, paint, 1, 2, 2, 1) ||
        xapi_RestorePaintWallpaper(window, paint, 2, 2, 1, 1, false) || xapi_EndPaint(window, paint))
        return 8;
    if (pixel(window, 1, 2) || pixel(window, 2, 2) != 0x00ff00)
        return 9;

    struct paint_control checkbox = {.key = 0x123456789, .type = PAINT_CHECKBOX, .x = 3, .y = 6, .value = -1};
    paint = xapi_BeginPaint(window, 64, 48);
    if (paint < 0 || xapi_PaintControls(window, paint, &checkbox, 1) || xapi_GetCheckbox(checkbox.key))
        return 10;
    xapi_CancelPaint(window, paint);
    if (xapi_GetCheckbox(checkbox.key))
        return 11;
    paint = xapi_BeginPaint(window, 64, 48);
    if (paint < 0 || xapi_PaintControls(window, paint, &checkbox, 1) || xapi_EndPaint(window, paint) ||
        xapi_GetCheckbox(checkbox.key) != 1 || xapi_GetCheckbox(checkbox.key + 1))
        return 12;
    xapi_DrawCheckbox(checkbox.key);
    return 0;
}

void _start(void)
{
    _exit(check_paint());
}
