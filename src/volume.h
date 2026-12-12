// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_VOLUME_H
#define XJ380LAYER_VOLUME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

enum { XJ_PATH = 1024, XJ_NAME = 256, XJ_FILE_LIMIT = 128 * 1024 * 1024 };

struct sqlite3;

struct volume {
    struct sqlite3 *db;
    int lock;
    char *path;
};

struct node {
    int64_t id;
    int64_t size;
    unsigned mode;
    struct timespec access, modify, change;
};

struct volume_task {
    pid_t pid, parent;
    unsigned windows;
    char name[32];
};

typedef int (*volume_entry)(void *, const char *, const struct node *);
typedef int (*volume_task_entry)(void *, const struct volume_task *);

#ifdef __cplusplus
extern "C" {
#endif

int volume_open(struct volume *);
void volume_close(struct volume *);
int volume_disconnect(struct volume *);
int volume_reconnect(struct volume *, bool fork_child);
int volume_path(const char *cwd, const char *path, char out[XJ_PATH]);
int volume_stat(struct volume *, const char *path, struct node *);
int volume_fstat(struct volume *, int64_t id, struct node *);
int volume_fdpath(struct volume *, int64_t id, char out[XJ_PATH]);
int volume_create(struct volume *, const char *path, unsigned mode, bool exclusive, struct node *);
int volume_remove(struct volume *, const char *path, bool directory);
int volume_rename(struct volume *, const char *from, const char *to);
int volume_mode(struct volume *, int64_t id, unsigned mode);
int volume_set_times(struct volume *, int64_t id, const struct timespec times[2]);
int volume_list(struct volume *, const char *path, volume_entry, void *);
int volume_resize(struct volume *, int64_t id, int64_t size);
int volume_allocate(struct volume *, int64_t id, int64_t size);
ssize_t volume_read(struct volume *, int64_t id, void *data, size_t length, int64_t offset);
ssize_t volume_write(struct volume *, int64_t id, const void *data, size_t length, int64_t *offset, bool append);
ssize_t volume_write_path(struct volume *, const char *path, const void *data, size_t length, int64_t offset);
int volume_image(struct volume *, const char *path, void **image, size_t *size);
int volume_image_bounded(struct volume *, const char *path, void **image, size_t *size, size_t limit);
int volume_replace(struct volume *, const char *path, const void *data, size_t size, unsigned mode);
int volume_task_set(struct volume *, const struct volume_task *);
void volume_task_remove(struct volume *, pid_t);
bool volume_task_alive(struct volume *, pid_t);
int volume_tasks(struct volume *, size_t, volume_task_entry, void *);
int volume_clipboard(struct volume *, void **data, size_t *size, uint64_t *revision);
int64_t volume_set_clipboard(struct volume *, const void *data, size_t size);
int volume_clear_clipboard(struct volume *, uint64_t revision);
int volume_clipboard_claim(struct volume *, uint64_t revision);
int volume_clipboard_consume(struct volume *, uint64_t revision);
void volume_clipboard_release(struct volume *, uint64_t revision);

#ifdef __cplusplus
}
#endif

#endif
