// SPDX-License-Identifier: Apache-2.0
#include "clipboard.h"
#include "guest.h"
#include "gui.h"

#include <errno.h>
#include <glib.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { CLIP_ENTRIES = 8, CLIP_MAX_BYTES = 64 * 1024 * 1024, CLIP_PASTES = 32 };

struct clip_input {
    uint32_t format, reserved;
    uint64_t pointer, length;
};

struct clip_offer {
    uint32_t size, version, count, reserved;
    struct clip_input entries[CLIP_ENTRIES];
};

struct clip_format {
    uint32_t format, reserved;
    uint64_t length;
};

struct clip_info {
    uint32_t size, version, count, reserved;
    uint64_t revision, window, control;
    struct clip_format entries[CLIP_ENTRIES];
};

struct paste {
    uint64_t id;
    struct clip_info info;
    void *blob;
    struct paste *next;
    time_t expiry;
    bool claimed;
};

static unsigned format_bit(unsigned format)
{
    return 1U << (format - 1);
}

static const char *clip_value(const void *blob, unsigned format, size_t *length)
{
    if (!blob)
        return NULL;
    const struct clip_info *info = blob;
    const char *data = (const char *)blob + sizeof(*info);
    for (unsigned i = 0; i < info->count; i++) {
        if (info->entries[i].format == format) {
            *length = info->entries[i].length;
            return data;
        }
        data += info->entries[i].length;
    }
    return NULL;
}

static int validate_files(const void *data, size_t length)
{
    uint32_t fields[4];
    if (length < sizeof(fields) || length > CLIP_TEXT_LIMIT + 4096)
        return -EINVAL;
    memcpy(fields, data, sizeof(fields));
    uint32_t count = fields[2];
    if (fields[0] != sizeof(fields) || fields[1] != 1 || !count || count > 256 || fields[3] > 1 ||
        length < sizeof(fields) + count * 8)
        return -EINVAL;
    const char *bytes = data;
    for (unsigned i = 0; i < count; i++) {
        uint32_t entry[2];
        memcpy(entry, bytes + sizeof(fields) + i * sizeof(entry), sizeof(entry));
        if (entry[0] < sizeof(fields) + count * 8 || entry[0] > length ||
            entry[1] < 2 || entry[1] > 4096 || entry[1] > length - entry[0])
            return -EINVAL;
        const char *path = bytes + entry[0];
        if (*path != '/' || path[entry[1] - 1] || !g_utf8_validate(path, entry[1] - 1, NULL))
            return -EINVAL;
    }
    return 0;
}

static int validate_value(unsigned format, const char *data, size_t size)
{
    if (format == CLIP_TEXT)
        return size <= CLIP_TEXT_LIMIT && g_utf8_validate(data, size, NULL) ? 0 : -EINVAL;
    if (format == CLIP_FILES)
        return validate_files(data, size);
    uint32_t fields[6];
    if (size < sizeof(fields))
        return -EINVAL;
    memcpy(fields, data, sizeof(fields));
    uint64_t width = fields[2], height = fields[3], stride = fields[4];
    return fields[0] == sizeof(fields) && fields[1] == 1 && !fields[5] &&
        width && height && stride >= width * 4 && stride * height == size - sizeof(fields) ? 0 : -EINVAL;
}

static int64_t store_offer(struct guest *guest, const void *blob, size_t size)
{
    int64_t revision = volume_set_clipboard(&guest->volume, blob, size);
    if (revision > 0 && guest->options->host_clipboard) {
        size_t length;
        const char *text = clip_value(blob, CLIP_TEXT, &length);
        if (text)
            gui_clipboard_offer(guest, text, length);
        else
            gui_clipboard_clear(guest);
    }
    return revision;
}

int64_t clipboard_set_text(struct guest *guest, const char *text, size_t size)
{
    int error = validate_value(CLIP_TEXT, text, size);
    if (error)
        return error;
    struct clip_info info = {.size = sizeof(info), .version = 1, .count = 1,
        .entries = {{.format = CLIP_TEXT, .length = size}}};
    char *blob = malloc(sizeof(info) + size);
    if (!blob)
        return -ENOMEM;
    memcpy(blob, &info, sizeof(info));
    memcpy(blob + sizeof(info), text, size);
    int64_t revision = store_offer(guest, blob, sizeof(info) + size);
    free(blob);
    return revision;
}

static int64_t publish(struct guest *guest, uint64_t address)
{
    struct clip_offer offer;
    int error = guest_read(guest, &offer, address, sizeof(offer));
    if (error)
        return error;
    if (offer.size != sizeof(offer) || offer.version != 1 || !offer.count ||
        offer.count > CLIP_ENTRIES || offer.reserved)
        return -EINVAL;

    struct clip_info info = {.size = sizeof(info), .version = 1, .count = offer.count};
    size_t bytes = 0;
    unsigned seen = 0;
    for (unsigned i = 0; i < offer.count; i++) {
        const struct clip_input *entry = &offer.entries[i];
        if (entry->format < CLIP_TEXT || entry->format > CLIP_FILES || entry->reserved ||
            (seen & format_bit(entry->format)) || entry->length > CLIP_MAX_BYTES - bytes)
            return -EINVAL;
        bytes += entry->length;
        seen |= format_bit(entry->format);
        info.entries[i] = (struct clip_format){.format = entry->format, .length = entry->length};
    }
    char *blob = malloc(sizeof(info) + bytes);
    if (!blob)
        return -ENOMEM;
    memcpy(blob, &info, sizeof(info));
    char *cursor = blob + sizeof(info);
    for (unsigned i = 0; i < offer.count && !error; i++) {
        const struct clip_input *entry = &offer.entries[i];
        error = guest_read(guest, cursor, entry->pointer, entry->length);
        if (!error)
            error = validate_value(entry->format, cursor, entry->length);
        cursor += entry->length;
    }
    int64_t result = error ? error : store_offer(guest, blob, sizeof(info) + bytes);
    free(blob);
    return result;
}

static int load_offer(struct guest *guest, void **blob, struct clip_info *info)
{
    uint64_t revision;
    size_t size;
    int error = volume_clipboard(&guest->volume, blob, &size, &revision);
    if (error)
        return error;
    if (size < sizeof(*info))
        return -ENODATA;
    memcpy(info, *blob, sizeof(*info));
    if (info->version != 1 || info->size != sizeof(*info) || info->count > CLIP_ENTRIES)
        return -ENODATA;
    size_t remaining = size - sizeof(*info);
    for (unsigned i = 0; i < info->count; i++) {
        if (info->entries[i].format < CLIP_TEXT || info->entries[i].format > CLIP_FILES ||
            info->entries[i].length > remaining)
            return -ENODATA;
        remaining -= info->entries[i].length;
    }
    info->revision = revision;
    return 0;
}

static void remove_paste(struct guest *guest, struct paste **link, bool release)
{
    struct paste *paste = *link;
    *link = paste->next;
    if (paste->claimed && release)
        volume_clipboard_release(&guest->volume, paste->info.revision);
    free(paste->blob);
    free(paste);
}

static time_t monotonic_seconds(void)
{
    struct timespec time = {0};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec;
}

static void expire_pastes(struct guest *guest)
{
    time_t time = monotonic_seconds();
    struct paste **link = &guest->pastes;
    while (*link) {
        if (!(*link)->claimed && (*link)->expiry < time)
            remove_paste(guest, link, false);
        else
            link = &(*link)->next;
    }
}

static int64_t new_paste(struct guest *guest, void *blob, struct clip_info info)
{
    expire_pastes(guest);
    unsigned count = 0;
    for (struct paste *paste = guest->pastes; paste; paste = paste->next)
        count++;
    if (count == CLIP_PASTES) {
        free(blob);
        return -ENOSPC;
    }
    struct paste *paste = malloc(sizeof(*paste));
    if (!paste) {
        free(blob);
        return -ENOMEM;
    }
    *paste = (struct paste){.id = ++guest->paste_serial, .info = info, .blob = blob,
        .next = guest->pastes, .expiry = monotonic_seconds() + 30};
    guest->pastes = paste;
    return paste->id;
}

int64_t clipboard_request(struct guest *guest, uint64_t window, uint64_t control, uint32_t formats)
{
    void *blob = NULL;
    struct clip_info info;
    int error = load_offer(guest, &blob, &info);
    if (!error) {
        unsigned included = 0;
        for (unsigned i = 0; i < info.count; i++)
            if (formats & format_bit(info.entries[i].format))
                info.entries[included++] = info.entries[i];
        if (!included)
            error = -ENODATA;
        else {
            memset(info.entries + included, 0, (CLIP_ENTRIES - included) * sizeof(*info.entries));
            info.count = included;
        }
    }
    if (error) {
        free(blob);
        return error;
    }
    info.window = window;
    info.control = control;
    return new_paste(guest, blob, info);
}

int64_t clipboard_text_request(struct guest *guest, uint64_t window, uint64_t control,
                                const char *text, size_t size)
{
    if (validate_value(CLIP_TEXT, text, size))
        return -EINVAL;
    struct clip_info info = {.size = sizeof(info), .version = 1, .count = 1,
        .window = window, .control = control, .entries = {{.format = CLIP_TEXT, .length = size}}};
    char *blob = malloc(sizeof(info) + size);
    if (!blob)
        return -ENOMEM;
    memcpy(blob, &info, sizeof(info));
    memcpy(blob + sizeof(info), text, size);
    return new_paste(guest, blob, info);
}

int64_t clipboard_edit_request(struct guest *guest, uint64_t window, uint64_t control)
{
    struct clip_info info = {.size = sizeof(info), .version = 1, .window = window, .control = control};
    return new_paste(guest, NULL, info);
}

void clipboard_cancel_window(struct guest *guest, uint64_t window)
{
    struct paste **link = &guest->pastes;
    while (*link) {
        if ((*link)->info.window == window && !(*link)->claimed)
            remove_paste(guest, link, true);
        else
            link = &(*link)->next;
    }
}

void clipboard_close(struct guest *guest, bool fork_child)
{
    while (guest->pastes)
        remove_paste(guest, &guest->pastes, !fork_child);
}

static int64_t read_value(const struct paste *paste, unsigned format, const char **data)
{
    bool allowed = false;
    for (unsigned i = 0; i < paste->info.count; i++)
        allowed |= paste->info.entries[i].format == format;
    if (!allowed)
        return -ENODATA;
    size_t length = 0;
    *data = clip_value(paste->blob, format, &length);
    return *data ? (int64_t)length : -ENODATA;
}

int64_t clipboard_read_value(struct guest *guest, uint64_t id, unsigned format, const char **data)
{
    expire_pastes(guest);
    for (struct paste *paste = guest->pastes; paste; paste = paste->next) {
        if (paste->id == id)
            return read_value(paste, format, data);
    }
    return -ESTALE;
}

int64_t clipboard_call(struct guest *guest, const uint64_t a[6])
{
    if (a[0] == 0)
        return publish(guest, a[1]);
    if (a[0] == 4) {
        void *blob = NULL;
        struct clip_info info;
        int error = load_offer(guest, &blob, &info);
        free(blob);
        return error ? error : guest_write(guest, a[2], &info, sizeof(info));
    }
    if (a[0] == 5) {
        int result = a[1] && a[1] < INT64_MAX ? volume_clear_clipboard(&guest->volume, a[1]) : -ESTALE;
        if (!result)
            gui_clipboard_clear(guest);
        return result;
    }
    if (a[0] > 6)
        return -EINVAL;
    expire_pastes(guest);
    struct paste **link = &guest->pastes;
    while (*link && (*link)->id != a[1])
        link = &(*link)->next;
    struct paste *paste = *link;
    if (!paste)
        return -ESTALE;
    switch (a[0]) {
    case 1:
        return guest_write(guest, a[2], &paste->info, sizeof(paste->info));
    case 2: {
        if (a[2] < CLIP_TEXT || a[2] > CLIP_FILES)
            return -EINVAL;
        const char *data;
        int64_t length = read_value(paste, a[2], &data);
        if (length < 0)
            return length;
        if (a[4] < (uint64_t)length)
            return -ENOSPC;
        int error = guest_write(guest, a[3], data, length);
        return error ? error : length;
    }
    case 3: {
        if (a[2] > 1)
            return -EINVAL;
        if (a[2]) {
            if (!paste->claimed)
                return -ESTALE;
            int error = volume_clipboard_consume(&guest->volume, paste->info.revision);
            if (error)
                return error;
        }
        remove_paste(guest, link, true);
        return 0;
    }
    case 6: {
        const char *files;
        int64_t length = read_value(paste, CLIP_FILES, &files);
        if (length < 0)
            return -ESTALE;
        uint32_t operation = 0;
        if (length >= 16)
            memcpy(&operation, files + 12, sizeof(operation));
        if (operation != 1)
            return -EINVAL;
        if (paste->claimed)
            return 0;
        for (struct paste *other = guest->pastes; other; other = other->next) {
            if (other->claimed && other->info.revision == paste->info.revision)
                return -EBUSY;
        }
        int error = volume_clipboard_claim(&guest->volume, paste->info.revision);
        if (!error)
            paste->claimed = true;
        return error;
    }
    default:
        return -EINVAL;
    }
}
