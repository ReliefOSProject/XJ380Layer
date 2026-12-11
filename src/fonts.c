// SPDX-License-Identifier: Apache-2.0
#include "guest.h"
#include "gui.h"
#include "xapi_text.h"

#include <errno.h>
#include <fontconfig/fontconfig.h>
#include <fontconfig/fcfreetype.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
    GUEST_FONT_COUNT = 4,
    GUEST_FONT_HANDLE_LIMIT = 1024,
    GUEST_FONT_FILE_LIMIT = 32 * 1024 * 1024,
};

struct guest_font_resource {
    int fd;
    uint64_t size;
    unsigned references;
    char family[256];
};

struct guest_font_handle {
    uint64_t value;
    unsigned resource;
};

struct guest_fonts {
    PangoFontMap *map;
    struct guest_font_resource resources[GUEST_FONT_COUNT];
    struct guest_font_handle handles[GUEST_FONT_HANDLE_LIMIT];
    uint64_t next_handle;
};

static const char *const font_names[GUEST_FONT_COUNT] = {
    "XJ380F.ttf", "XJ380C.ttf", "XJ380L.ttf", "XJ380B.ttf",
};

static struct guest_fonts *font_state(struct guest *guest)
{
    if (!guest->fonts) {
        struct guest_fonts *fonts = calloc(1, sizeof(*fonts));
        if (!fonts)
            return NULL;
        for (size_t i = 0; i < GUEST_FONT_COUNT; i++)
            fonts->resources[i].fd = -1;
        fonts->next_handle = 1;
        guest->fonts = fonts;
    }
    return guest->fonts;
}

static int make_font_map(struct guest_fonts *fonts)
{
    PangoFontMap *map = pango_cairo_font_map_new();
    if (!map || !PANGO_IS_FC_FONT_MAP(map)) {
        if (map)
            g_object_unref(map);
        return -ENOMEM;
    }

    FcConfig *config = FcConfigCreate();
    if (!config) {
        g_object_unref(map);
        return -ENOMEM;
    }
    if (!FcConfigParseAndLoad(config, NULL, FcTrue) || !FcConfigBuildFonts(config)) {
        FcConfigDestroy(config);
        g_object_unref(map);
        return -EIO;
    }
    pango_fc_font_map_set_config(PANGO_FC_FONT_MAP(map), config);
    FcConfigDestroy(config);
    fonts->map = map;
    return 0;
}

static int font_descriptor(int fd, char path[64])
{
    int length = snprintf(path, 64, "/proc/self/fd/%d", fd);
    return length > 0 && length < 64 ? 0 : -EOVERFLOW;
}

static int write_font_file(int fd, const void *image, size_t size)
{
    const unsigned char *next = image;
    while (size) {
        ssize_t written = write(fd, next, size);
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0)
            return -errno;
        if (!written)
            return -EIO;
        next += written;
        size -= (size_t)written;
    }
    return lseek(fd, 0, SEEK_SET) < 0 ? -errno : 0;
}

static int refresh_font_map(struct guest_fonts *fonts)
{
    if (!fonts->map)
        return 0;
    FcConfig *config = pango_fc_font_map_get_config(PANGO_FC_FONT_MAP(fonts->map));
    if (!config)
        return -EIO;
    FcConfigAppFontClear(config);
    for (size_t i = 0; i < GUEST_FONT_COUNT; i++) {
        struct guest_font_resource *resource = &fonts->resources[i];
        if (!resource->references)
            continue;
        char descriptor[64];
        int error = font_descriptor(resource->fd, descriptor);
        if (error || !FcConfigAppFontAddFile(config, (const FcChar8 *)descriptor))
            return error ? error : -EIO;
    }
    if (!FcConfigBuildFonts(config))
        return -EIO;
    pango_fc_font_map_config_changed(PANGO_FC_FONT_MAP(fonts->map));
    pango_fc_font_map_cache_clear(PANGO_FC_FONT_MAP(fonts->map));
    for (size_t i = 0; i < GUEST_FONT_COUNT; i++) {
        struct guest_font_resource *resource = &fonts->resources[i];
        if (resource->fd < 0 || resource->references)
            continue;
        close(resource->fd);
        *resource = (struct guest_font_resource){.fd = -1};
    }
    return 0;
}

static int load_font_resource(struct guest *guest, struct guest_fonts *fonts, unsigned role)
{
    struct guest_font_resource *resource = &fonts->resources[role];
    if (resource->fd >= 0)
        return 0;

    int error = make_font_map(fonts);
    if (error)
        return error;

    char guest_path[XJ_PATH];
    int length = snprintf(guest_path, sizeof(guest_path), "/system/resources/font/%s", font_names[role]);
    if (length < 0 || (size_t)length >= sizeof(guest_path))
        return -ENAMETOOLONG;
    void *image = NULL;
    size_t size = 0;
    error = volume_image_bounded(&guest->volume, guest_path, &image, &size, GUEST_FONT_FILE_LIMIT);
    if (error)
        return error;
    if (!size) {
        free(image);
        return -EINVAL;
    }

    char temporary[] = "/tmp/xj380-font-XXXXXX";
    int fd = mkstemp(temporary);
    if (fd < 0) {
        error = -errno;
        free(image);
        return error;
    }
    unlink(temporary);
    error = write_font_file(fd, image, size);
    free(image);
    if (error) {
        close(fd);
        return error;
    }

    char descriptor[64];
    error = font_descriptor(fd, descriptor);
    if (error) {
        close(fd);
        return error;
    }
    FcPattern *pattern = FcFreeTypeQuery((const FcChar8 *)descriptor, 0, NULL, NULL);
    if (!pattern) {
        close(fd);
        return -EINVAL;
    }
    FcChar8 *family = NULL;
    FcResult result = FcPatternGetString(pattern, FC_FAMILY, 0, &family);
    if (result != FcResultMatch || !family || !family[0] || strlen((const char *)family) >= sizeof(resource->family)) {
        FcPatternDestroy(pattern);
        close(fd);
        return -EINVAL;
    }

    FcConfig *config = pango_fc_font_map_get_config(PANGO_FC_FONT_MAP(fonts->map));
    if (!config || !FcConfigAppFontAddFile(config, (const FcChar8 *)descriptor) || !FcConfigBuildFonts(config)) {
        FcPatternDestroy(pattern);
        close(fd);
        return -EINVAL;
    }
    pango_fc_font_map_config_changed(PANGO_FC_FONT_MAP(fonts->map));
    strcpy(resource->family, (const char *)family);
    FcPatternDestroy(pattern);
    resource->fd = fd;
    resource->size = size;
    return 0;
}

static int font_role(const char *name)
{
    for (unsigned i = 0; i < GUEST_FONT_COUNT; i++)
        if (strcmp(name, font_names[i]) == 0)
            return (int)i;
    return -1;
}

static struct guest_font_handle *find_handle(struct guest_fonts *fonts, uint64_t handle)
{
    for (size_t i = 0; i < GUEST_FONT_HANDLE_LIMIT; i++)
        if (fonts->handles[i].value == handle)
            return &fonts->handles[i];
    return NULL;
}

int guest_font_load(struct guest *guest, const char *name, uint64_t output)
{
    if (!name || !output || guest_check(guest, output, sizeof(struct xapi_ttf), PROT_READ | PROT_WRITE))
        return -EFAULT;
    struct xapi_ttf current, empty = {0};
    int error = guest_read(guest, &current, output, sizeof(current));
    if (error)
        return error;
    if (memcmp(&current, &empty, sizeof(current)) != 0)
        return -EBUSY;

    int role = font_role(name);
    if (role < 0)
        return -ENOENT;
    struct guest_fonts *fonts = font_state(guest);
    if (!fonts)
        return -ENOMEM;
    struct guest_font_handle *slot = NULL;
    for (size_t i = 0; i < GUEST_FONT_HANDLE_LIMIT; i++)
        if (!fonts->handles[i].value) {
            slot = &fonts->handles[i];
            break;
        }
    if (!slot || !fonts->next_handle)
        return -ENFILE;
    error = load_font_resource(guest, fonts, (unsigned)role);
    if (error)
        return error;

    uint64_t handle = fonts->next_handle++;
    *slot = (struct guest_font_handle){.value = handle, .resource = (unsigned)role};
    fonts->resources[role].references++;
    struct xapi_ttf font = {
        .size = sizeof(font), .version = 1, .handle = handle,
        .font = (unsigned)role, .file_size = fonts->resources[role].size,
    };
    error = guest_write(guest, output, &font, sizeof(font));
    if (error) {
        *slot = (struct guest_font_handle){0};
        fonts->resources[role].references--;
        refresh_font_map(fonts);
    }
    return error;
}

int guest_font_unload(struct guest *guest, uint64_t address)
{
    if (!address || guest_check(guest, address, sizeof(struct xapi_ttf), PROT_READ | PROT_WRITE))
        return -EFAULT;
    struct xapi_ttf font, empty = {0};
    int error = guest_read(guest, &font, address, sizeof(font));
    if (error)
        return error;
    if (memcmp(&font, &empty, sizeof(font)) == 0)
        return 0;
    if (font.size != sizeof(font) || font.version != 1 || !font.handle || font.reserved)
        return -EBADF;
    struct guest_font_handle *handle = guest->fonts ? find_handle(guest->fonts, font.handle) : NULL;
    if (!handle || handle->resource >= GUEST_FONT_COUNT)
        return -EBADF;
    struct guest_fonts *fonts = guest->fonts;
    struct guest_font_resource *resource = &fonts->resources[handle->resource];
    *handle = (struct guest_font_handle){0};
    if (resource->references)
        resource->references--;
    error = guest_write(guest, address, &empty, sizeof(empty));
    int release_error = resource->references ? 0 : refresh_font_map(fonts);
    return error ? error : release_error;
}

const char *guest_font_family(struct guest *guest, uint64_t handle, PangoFontMap **map)
{
    if (map)
        *map = NULL;
    if (!guest->fonts || !guest->fonts->map)
        return NULL;
    struct guest_font_handle *entry = find_handle(guest->fonts, handle);
    if (!entry || entry->resource >= GUEST_FONT_COUNT)
        return NULL;
    if (map)
        *map = guest->fonts->map;
    return guest->fonts->resources[entry->resource].family;
}

void guest_fonts_exec(struct guest *guest)
{
    if (guest->fonts) {
        memset(guest->fonts->handles, 0, sizeof(guest->fonts->handles));
        for (size_t i = 0; i < GUEST_FONT_COUNT; i++)
            guest->fonts->resources[i].references = 0;
        refresh_font_map(guest->fonts);
    }
}

void guest_fonts_close(struct guest *guest)
{
    struct guest_fonts *fonts = guest->fonts;
    guest->fonts = NULL;
    if (!fonts)
        return;
    if (fonts->map)
        g_object_unref(fonts->map);
    for (size_t i = 0; i < GUEST_FONT_COUNT; i++)
        if (fonts->resources[i].fd >= 0)
            close(fonts->resources[i].fd);
    free(fonts);
}
