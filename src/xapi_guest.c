// SPDX-License-Identifier: Apache-2.0
#include "paint_abi.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int vprintf(const char *, va_list);

#define arg(pointer) ((uintptr_t)(pointer))

void xapi_Printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

_Noreturn void xapi_Exit(uint64_t status)
{
    exit((int)status);
}

void *xapi_AllocateMemory(uint64_t bytes)
{
    return malloc(bytes);
}

void xapi_FreeMemory(void *pointer)
{
    free(pointer);
}

void xapi_SearchFile(const char *path, int32_t *count, void **entries)
{
    if (!count || !entries)
        return;
    *count = 0;
    *entries = NULL;
    int64_t result = enter_syscall(7416, arg(path), arg(count), arg(entries), 0, 0, 0);
    if (result < 0)
        *count = (int32_t)result;
}

void xapi_DrawRect(uint64_t window, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2,
                   uint32_t rgb, bool filled)
{
    enter_syscall(filled ? 7399 : 7398, window, x1, y1, x2, y2, rgb);
}

void xapi_DrawTextl(uint64_t window, uint32_t x, uint32_t y, const char *text,
                    uint32_t size, uint32_t rgb, uint32_t *width)
{
    uint64_t position = ((uint64_t)x << 32) | y;
    enter_syscall(7414, window, position, arg(text), size, rgb, arg(width));
}

void xapi_DrawSWText(uint64_t window, uint32_t x, uint32_t y, const char *text, uint32_t rgb)
{
    enter_syscall(7415, window, x, y >= 2 ? y - 2 : y, arg(text), 10, rgb);
}

int SetTimedMsgPrcor(uint64_t window, void (*callback)(uint64_t, uint64_t, uint64_t))
{
    return (int)enter_syscall(7405, window, arg(callback), 1, 0, 0, 0);
}

uint64_t xapi_PutTextInputBox(uint64_t window, uint64_t x, uint64_t y, uint64_t width,
                             const char *text)
{
    return enter_syscall(7456, window, x, y, width, arg(text), 0);
}

int64_t xapi_BeginPaint(uint64_t window, uint32_t width, uint32_t height)
{
    return enter_syscall(7494, 0, window, width, height, 0, 0);
}

int64_t xapi_EndPaint(uint64_t window, uint64_t paint)
{
    return enter_syscall(7494, 1, window, paint, 0, 0, 0);
}

void xapi_CancelPaint(uint64_t window, uint64_t paint)
{
    enter_syscall(7494, 2, window, paint, 0, 0, 0);
}

int64_t xapi_PaintControls(uint64_t window, uint64_t paint, void *controls, uint32_t count)
{
    struct {
        uint32_t bytes, version, count, reserved;
        uint64_t controls;
    } request = {sizeof(request), 1, count, 0, arg(controls)};
    return enter_syscall(7494, 3, window, paint, arg(&request), 0, 0);
}

int64_t xapi_PaintBitmapOver(uint64_t window, uint64_t paint, int32_t x, int32_t y,
                            uint32_t width, uint32_t height, const void *pixels)
{
    struct paint_bitmap bitmap = {sizeof(bitmap), 0, {x, y, width, height}, arg(pixels)};
    return enter_syscall(7494, PAINT_BITMAP_OVER, window, paint, arg(&bitmap), 0, 0);
}

int64_t xapi_SavePaintCheckpoint(uint64_t window, uint64_t paint)
{
    return enter_syscall(7494, PAINT_SAVE_CHECKPOINT, window, paint, 0, 0, 0);
}

int64_t xapi_RestorePaintCheckpoint(uint64_t window, uint64_t paint, int32_t x, int32_t y,
                                    uint32_t width, uint32_t height)
{
    struct paint_rect rect = {x, y, width, height};
    return enter_syscall(7494, PAINT_RESTORE_CHECKPOINT, window, paint, arg(&rect), 0, 0);
}

int64_t xapi_SavePaintWallpaper(uint64_t window, uint64_t paint)
{
    return enter_syscall(7494, PAINT_SAVE_WALLPAPER, window, paint, 0, 0, 0);
}

int64_t xapi_RestorePaintWallpaper(uint64_t window, uint64_t paint, int32_t x, int32_t y,
                                   uint32_t width, uint32_t height, bool opaque)
{
    struct paint_rect rect = {x, y, width, height};
    unsigned operation = opaque ? PAINT_RESTORE_OPAQUE_WALLPAPER : PAINT_RESTORE_WALLPAPER;
    return enter_syscall(7494, operation, window, paint, arg(&rect), 0, 0);
}

int64_t xapi_ClipboardSetData(const void *offer)
{
    return enter_syscall(7492, 0, arg(offer), 0, 0, 0, 0);
}

int64_t xapi_ClipboardSetText(const char *text, uint64_t bytes)
{
    struct {
        uint32_t size, version, count, reserved;
        struct { uint32_t format, reserved; uint64_t data, bytes; } entries[8];
    } offer = {sizeof(offer), 1, 1, 0, {{1, 0, arg(text), bytes}}};
    return xapi_ClipboardSetData(&offer);
}

int64_t xapi_ClipboardQuery(void *info)
{
    return enter_syscall(7492, 4, 0, arg(info), 0, 0, 0);
}

int64_t xapi_ClipboardAttach(uint64_t window, uint32_t profile, uint32_t formats)
{
    return enter_syscall(7493, 0, window, profile, formats, 0, 0);
}

int64_t xapi_RequestPaste(uint64_t window, uint64_t control)
{
    return enter_syscall(7493, 1, window, control, 0, 0, 0);
}

int64_t xapi_GetPasteInfo(uint64_t paste, void *info)
{
    return enter_syscall(7492, 1, paste, arg(info), 0, 0, 0);
}

int64_t xapi_ReadPaste(uint64_t paste, uint32_t format, void *buffer, uint64_t bytes)
{
    return enter_syscall(7492, 2, paste, format, arg(buffer), bytes, 0);
}

int64_t xapi_FinishPaste(uint64_t paste, uint32_t result)
{
    return enter_syscall(7492, 3, paste, result, 0, 0, 0);
}

int64_t xapi_ClipboardClaimMove(uint64_t paste)
{
    return enter_syscall(7492, 6, paste, 0, 0, 0, 0);
}

int64_t xapi_TextInputGetSelection(uint64_t window, uint64_t control, void *selection)
{
    return enter_syscall(7493, 2, window, control, arg(selection), 0, 0);
}

int64_t xapi_TextInputSetSelection(uint64_t window, uint64_t control, const void *selection)
{
    return enter_syscall(7493, 2, window, control, arg(selection), 1, 0);
}

int64_t xapi_TextInputSetFlags(uint64_t window, uint64_t control, uint32_t flags)
{
    return enter_syscall(7493, 3, window, control, flags, 0, 0);
}
