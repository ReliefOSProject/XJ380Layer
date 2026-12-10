// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_FILES_H
#define XJ380LAYER_FILES_H

#include "volume.h"
#include <stdint.h>

#define XJ_UNHANDLED INT64_MIN

struct guest;
struct pollfd;
struct file_state;
enum { XJ_FDS = 512 };

struct file {
    int64_t inode;
    struct file_state *state;
    int host;
    int flags;
    unsigned refs;
    bool socket;
    bool resolver;
};

struct fd_entry {
    struct file *file;
    int flags;
};

int files_init(struct guest *);
int files_redirect_stdio(struct guest *, int tty);
void xapi_files_reset(struct guest *);
void files_close(struct guest *, bool exec_only);
int fd_add(struct guest *, int host, int64_t inode, int flags);
int fd_host(struct guest *, int fd);
int fd_socket_add(struct guest *, int host, int flags);
int fd_socket_host(struct guest *, int fd);
int fd_close(struct guest *, int fd);
int guest_path(struct guest *, int fd, uint64_t address, char out[XJ_PATH]);
int64_t guest_poll(struct guest *, struct pollfd *, size_t, int);
int64_t file_call(struct guest *, uint64_t, const uint64_t[6]);
int64_t xapi_file_call(struct guest *, uint64_t, const uint64_t[6]);

#endif
