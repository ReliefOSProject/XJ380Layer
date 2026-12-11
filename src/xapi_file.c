// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

enum { INOUT_MAX = 1024 * 1024 };
enum { XAPI_MOUNT_INFO = 7505, XAPI_MOUNT_LIST = 7509, MOUNT_LIMIT = 256 };

struct mount_info {
    uint64_t total, free, available;
    uint32_t flags, reserved;
    char name[256], filesystem[32];
};

_Static_assert(sizeof(struct mount_info) == 320, "XAPI mount info size");

struct xfile {
    uint64_t length;
    uint64_t buffer;
};

struct file_view {
    uint64_t handle;
    struct xfile file;
    uint64_t checksum;
    char path[XJ_PATH];
    struct file_view *next;
};

struct listing_entry {
    char name[XJ_NAME];
    uint64_t length;
    uint64_t type;
};

struct listing {
    struct listing_entry *entries;
    size_t count, capacity;
};

static int append_listing(void *context, const char *name, const struct node *node)
{
    struct listing *list = context;
    if (list->count >= 65536)
        return -EOVERFLOW;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 32;
        struct listing_entry *next = realloc(list->entries, capacity * sizeof(*next));
        if (!next)
            return -ENOMEM;
        list->entries = next;
        list->capacity = capacity;
    }
    struct listing_entry *entry = &list->entries[list->count++];
    *entry = (struct listing_entry){.length = node->size, .type = S_ISDIR(node->mode)};
    size_t length = strlen(name);
    if (length >= sizeof(entry->name))
        return -ENAMETOOLONG;
    memcpy(entry->name, name, length + 1);
    return 0;
}

static int list_directory(struct guest *guest, const char *path, uint64_t count_out,
                          uint64_t entries_out)
{
    struct listing list = {0};
    int error = volume_list(&guest->volume, path, append_listing, &list);
    uint64_t address = 0;
    size_t bytes = list.count * sizeof(*list.entries);
    if (!error && bytes) {
        address = guest_alloc(guest, bytes, PROT_READ | PROT_WRITE);
        error = address ? guest_write(guest, address, list.entries, bytes) : -ENOMEM;
    }
    int32_t count = error ? 0 : (int32_t)list.count;
    if (error && address) {
        guest_release(guest, address, bytes);
        address = 0;
    }
    int write_error = guest_write(guest, count_out, &count, sizeof(count));
    if (!write_error)
        write_error = guest_write(guest, entries_out, &address, sizeof(address));
    if (write_error && address)
        guest_release(guest, address, bytes);
    free(list.entries);
    return write_error ? write_error : error;
}

static uint64_t checksum(const void *bytes, size_t size)
{
    const unsigned char *data = bytes;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; i++) {
        hash ^= data[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t open_view(struct guest *guest, const char *path)
{
    struct file_view *view = calloc(1, sizeof(*view));
    if (!view)
        return 0;
    void *bytes;
    size_t length;
    int error = volume_image(&guest->volume, path, &bytes, &length);
    if (error) {
        free(view);
        return 0;
    }
    view->handle = guest_alloc(guest, sizeof(view->file) + length, PROT_READ | PROT_WRITE);
    view->file = (struct xfile){length, length ? view->handle + sizeof(view->file) : 0};
    if (!view->handle || guest_write(guest, view->handle, &view->file, sizeof(view->file)) ||
        guest_write(guest, view->file.buffer, bytes, length)) {
        if (view->handle)
            guest_release(guest, view->handle, sizeof(view->file) + length);
        free(view);
        free(bytes);
        return 0;
    }
    view->checksum = checksum(bytes, length);
    free(bytes);
    strcpy(view->path, path);
    view->next = guest->views;
    guest->views = view;
    return view->handle;
}

static int close_view(struct guest *guest, uint64_t handle)
{
    struct file_view **next = &guest->views;
    while (*next && (*next)->handle != handle)
        next = &(*next)->next;
    if (!*next)
        return handle ? -EINVAL : 0;
    struct file_view *view = *next;
    *next = view->next;

    // A file view is a snapshot. Persist edited data without overwriting an
    // unchanged file that might have been updated by another guest process.
    struct xfile file;
    int error = guest_read(guest, &file, handle, sizeof(file));
    if (!error && file.length > XJ_FILE_LIMIT)
        error = -EFBIG;
    void *bytes = NULL;
    if (!error && file.length) {
        bytes = malloc(file.length);
        error = bytes ? guest_read(guest, bytes, file.buffer, file.length) : -ENOMEM;
    }
    if (!error && file.length &&
        (file.length != view->file.length || checksum(bytes, file.length) != view->checksum))
        error = volume_replace(&guest->volume, view->path, bytes, file.length, 0644);
    guest_release(guest, view->handle, sizeof(view->file) + view->file.length);
    free(bytes);
    free(view);
    return error;
}

void xapi_files_reset(struct guest *guest)
{
    while (guest->views) {
        struct file_view *view = guest->views;
        guest->views = view->next;
        free(view);
    }
}

int64_t xapi_file_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    if (number == 7388)
        return close_view(guest, a[0]);
    if (number == XAPI_MOUNT_LIST) {
        if (!a[1] || a[1] > MOUNT_LIMIT)
            return -EINVAL;
        const char root[XJ_PATH] = "/";
        int error = guest_write(guest, a[0], root, sizeof(root));
        return error ? error : 1;
    }
    if (number == 7471) {
        if (a[1] > 65536)
            return -EINVAL;
        return a[0] ? guest_release(guest, a[0], (a[1] ? a[1] : 1) * sizeof(struct listing_entry)) : 0;
    }
    switch (number) {
    case 7387: case 7416: case 7420: case 7421: case 7422: case 7423: case 7424:
    case 7425: case 7444: case XAPI_MOUNT_INFO:
        break;
    default:
        return XJ_UNHANDLED;
    }
    char path[XJ_PATH], target[XJ_PATH];
    int error = guest_path(guest, AT_FDCWD, a[0], path);
    if (error)
        return number == 7387 ? 0 : error;
    struct node node;
    switch (number) {
    case 7387:
        return open_view(guest, path);
    case 7416:
        return list_directory(guest, path, a[1], a[2]);
    case 7420:
        return file_call(guest, 2, (const uint64_t[]){a[0], O_RDONLY | O_CREAT, 0644, 0, 0, 0});
    case 7421:
    case 7444:
        return volume_remove(&guest->volume, path, number == 7444);
    case 7422:
        error = guest_path(guest, AT_FDCWD, a[1], target);
        return error ? error : volume_rename(&guest->volume, path, target);
    case 7425:
        return volume_create(&guest->volume, path, S_IFDIR | 0755, true, &node);
    case XAPI_MOUNT_INFO: {
        if (strcmp(path, "/")) {
            error = volume_stat(&guest->volume, path, &node);
            return error ? error : -ENODEV;
        }
        const struct mount_info info = {.name = "/", .filesystem = "sqlite"};
        return guest_write(guest, a[1], &info, sizeof(info));
    }
    default:
        break;
    }
    if (number == 7423) {
        error = volume_stat(&guest->volume, path, &node);
        if (error)
            return error;
    }
    if ((int64_t)a[3] < 0)
        return -EINVAL;
    if (!a[2])
        return 0;
    size_t count = a[2] < INOUT_MAX ? a[2] : INOUT_MAX;
    void *buffer = malloc(count);
    if (!buffer)
        return -ENOMEM;
    ssize_t result;
    if (number == 7423) {
        result = volume_read(&guest->volume, node.id, buffer, count, (int64_t)a[3]);
        if (result > 0) {
            error = guest_write(guest, a[1], buffer, (size_t)result);
            if (error)
                result = error;
        }
    } else {
        error = guest_read(guest, buffer, a[1], count);
        result = error ? error : volume_write_path(&guest->volume, path, buffer, count, (int64_t)a[3]);
    }
    free(buffer);
    return result;
}
