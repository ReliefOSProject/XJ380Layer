// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

struct file_state {
    pthread_mutex_t lock;
    int64_t offset;
    int status;
    size_t response_size;
    char response[1025];
};

static int init_state(struct file *file)
{
    struct file_state *state = mmap(NULL, sizeof(*state), PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (state == MAP_FAILED)
        return -errno;
    pthread_mutexattr_t attr;
    int error = pthread_mutexattr_init(&attr);
    if (!error) {
        error = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
        if (!error)
            error = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
        if (!error)
            error = pthread_mutex_init(&state->lock, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    if (error) {
        munmap(state, sizeof(*state));
        return -error;
    }
    state->status = file->flags & (O_APPEND | O_NONBLOCK);
    file->state = state;
    return 0;
}

static int lock_state(struct file_state *state)
{
    int error = pthread_mutex_lock(&state->lock);
    if (error == EOWNERDEAD)
        error = pthread_mutex_consistent(&state->lock);
    return -error;
}

static struct file *get_file(struct guest *guest, int fd)
{
    return fd >= 0 && fd < XJ_FDS ? guest->fds[fd].file : NULL;
}

int fd_close(struct guest *guest, int fd)
{
    struct file *file = get_file(guest, fd);
    if (!file)
        return -EBADF;
    guest->fds[fd] = (struct fd_entry){0};
    if (--file->refs == 0) {
        if (file->host >= 0)
            close(file->host);
        if (file->state)
            munmap(file->state, sizeof(*file->state));
        free(file);
    }
    return 0;
}

static int new_fd(struct guest *guest, int first)
{
    for (int fd = first; fd < XJ_FDS; fd++) {
        if (!guest->fds[fd].file)
            return fd;
    }
    return -EMFILE;
}

int fd_add(struct guest *guest, int host, int64_t inode, int flags)
{
    int fd = new_fd(guest, 0);
    struct file *file = fd < 0 ? NULL : malloc(sizeof(*file));
    if (!file) {
        if (host >= 0)
            close(host);
        return fd < 0 ? fd : -ENOMEM;
    }
    *file = (struct file){.inode = inode, .host = host, .flags = flags & ~O_CLOEXEC, .refs = 1};
    if (host < 0) {
        int error = init_state(file);
        if (error) {
            free(file);
            return error;
        }
    }
    guest->fds[fd] = (struct fd_entry){file, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0};
    return fd;
}

int fd_host(struct guest *guest, int fd)
{
    struct file *file = get_file(guest, fd);
    return file && file->host >= 0 ? file->host : -EBADF;
}

int fd_socket_add(struct guest *guest, int host, int flags)
{
    int fd = fd_add(guest, host, 0, flags | O_RDWR);
    if (fd >= 0)
        guest->fds[fd].file->socket = true;
    return fd;
}

int fd_socket_host(struct guest *guest, int fd)
{
    struct file *file = get_file(guest, fd);
    return !file ? -EBADF : file->socket ? file->host : -ENOTSOCK;
}

int files_init(struct guest *guest)
{
    for (int fd = 0; fd < 3; fd++) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        int flags = fd == 0 ? O_RDONLY : O_WRONLY;
        if (copy == -1) {
            if (errno != EBADF)
                return -errno;
            continue;
        }
        struct file *file = malloc(sizeof(*file));
        if (!file) {
            close(copy);
            return -ENOMEM;
        }
        *file = (struct file){.host = copy, .flags = flags, .refs = 1};
        guest->fds[fd].file = file;
    }
    return 0;
}

int files_redirect_stdio(struct guest *guest, int tty)
{
    struct file *files[3];
    for (int fd = 0; fd < 3; fd++) {
        int copy = fcntl(tty, F_DUPFD_CLOEXEC, 3);
        int error = copy < 0 ? -errno : 0;
        files[fd] = error ? NULL : malloc(sizeof(*files[fd]));
        if (!files[fd]) {
            if (copy >= 0)
                close(copy);
            for (int i = 0; i < fd; i++) {
                close(files[i]->host);
                free(files[i]);
            }
            return error ? error : -ENOMEM;
        }
        *files[fd] = (struct file){.host = copy, .flags = fd ? O_WRONLY : O_RDONLY, .refs = 1};
    }
    for (int fd = 0; fd < 3; fd++) {
        fd_close(guest, fd);
        guest->fds[fd].file = files[fd];
    }
    return 0;
}

void files_close(struct guest *guest, bool exec_only)
{
    for (int fd = 0; fd < XJ_FDS; fd++) {
        if (!exec_only || (guest->fds[fd].flags & FD_CLOEXEC))
            fd_close(guest, fd);
    }
}

int guest_path(struct guest *guest, int fd, uint64_t address, char out[XJ_PATH])
{
    char name[XJ_PATH], dir[XJ_PATH];
    int error = guest_string(guest, address, name, sizeof(name));
    if (error)
        return error;

    const char *base = guest->cwd;
    if (name[0] != '/' && fd != AT_FDCWD) {
        struct file *file = get_file(guest, fd);
        if (!file)
            return -EBADF;
        struct node node;
        error = volume_fstat(&guest->volume, file->inode, &node);
        if (error)
            return file->inode ? error : -ENOTDIR;
        if (!S_ISDIR(node.mode))
            return -ENOTDIR;
        error = volume_fdpath(&guest->volume, file->inode, dir);
        if (error)
            return error;
        base = dir;
    }
    return volume_path(base, name, out);
}

static int open_file(struct guest *guest, int dirfd, uint64_t address, int flags, unsigned mode)
{
    char path[XJ_PATH];
    int error = guest_path(guest, dirfd, address, path);
    if (error)
        return error;
    if ((flags & O_ACCMODE) == 3)
        return -EINVAL;
    if (!strcmp(path, "/run/dns/resolve")) {
        if (guest->options->offline)
            return -ENETDOWN;
        int fd = fd_add(guest, -1, 0, flags);
        if (fd >= 0)
            guest->fds[fd].file->resolver = true;
        return fd;
    }
    if (!strcmp(path, "/dev/null")) {
        int fd = open("/dev/null", (flags & O_ACCMODE) | O_CLOEXEC);
        return fd < 0 ? -errno : fd_add(guest, fd, 0, flags);
    }
    if (!strcmp(path, "/dev/random") || !strcmp(path, "/dev/urandom")) {
        if ((flags & O_ACCMODE) != O_RDONLY)
            return -EACCES;
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        return fd < 0 ? -errno : fd_add(guest, fd, 0, flags);
    }
    struct node node;
    if (flags & O_CREAT)
        error = volume_create(&guest->volume, path, S_IFREG | (mode & 0777 & ~guest->file_mask),
                              (flags & O_EXCL) != 0, &node);
    else
        error = volume_stat(&guest->volume, path, &node);
    if (error)
        return error;

    if (S_ISDIR(node.mode) && ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC)))
        return -EISDIR;
    if ((flags & O_DIRECTORY) && !S_ISDIR(node.mode))
        return -ENOTDIR;
    if ((flags & O_TRUNC) && (error = volume_resize(&guest->volume, node.id, 0)))
        return error;
    return fd_add(guest, -1, node.id, flags);
}

static int64_t resolver_io(struct guest *guest, struct file *file, uint64_t address,
                           size_t size, bool writing)
{
    struct file_state *state = file->state;
    int result = lock_state(state);
    if (result)
        return result;
    if (writing) {
        char query[320];
        if (size >= sizeof(query))
            result = -EINVAL;
        else if (!(result = guest_read(guest, query, address, size))) {
            query[size] = 0;
            result = resolve_name(query, state->response, sizeof(state->response));
            if (result >= 0) {
                state->response_size = result;
                state->offset = 0;
                result = (int)size;
            }
        }
    } else {
        size_t remaining = state->response_size - state->offset;
        size_t count = size < remaining ? size : remaining;
        result = guest_write(guest, address, state->response + state->offset, count);
        if (!result) {
            state->offset += count;
            result = (int)count;
        }
    }
    pthread_mutex_unlock(&state->lock);
    return result;
}

static int64_t file_io(struct guest *guest, int fd, uint64_t address, uint64_t size,
                       bool writing, bool positioned, int64_t position)
{
    struct file *file = get_file(guest, fd);
    if (file && file->resolver)
        return positioned ? -ESPIPE : resolver_io(guest, file, address, size, writing);
    if (!file || (file->flags & O_ACCMODE) == (writing ? O_RDONLY : O_WRONLY))
        return -EBADF;
    if (size > 1024 * 1024)
        size = 1024 * 1024;
    if (!size)
        return 0;
    if (positioned && position < 0)
        return -EINVAL;

    char *buffer = malloc((size_t)size);
    if (!buffer)
        return -ENOMEM;
    int64_t result = writing ? guest_read(guest, buffer, address, size)
        : guest_check(guest, address, size, PROT_WRITE);
    if (result)
        goto out;

    if (file->host >= 0) {
        if (positioned)
            result = writing ? pwrite(file->host, buffer, size, position)
                             : pread(file->host, buffer, size, position);
        else
            result = writing ? write(file->host, buffer, size) : read(file->host, buffer, size);
        if (result < 0)
            result = -errno;
    } else {
        struct file_state *state = file->state;
        if (!positioned && (result = lock_state(state)))
            goto out;
        int64_t offset = positioned ? position : state->offset;
        if (writing) {
            result = volume_write(&guest->volume, file->inode, buffer, size,
                                  &offset, !positioned && (state->status & O_APPEND));
        } else {
            result = volume_read(&guest->volume, file->inode, buffer, size, offset);
            if (result >= 0)
                offset += result;
        }
        if (!positioned) {
            if (result >= 0)
                state->offset = offset;
            pthread_mutex_unlock(&state->lock);
        }
    }
    if (!writing && result > 0) {
        int error = guest_write(guest, address, buffer, (size_t)result);
        if (error)
            result = error;
    }
out:
    free(buffer);
    return result;
}

static int64_t file_iov(struct guest *guest, int fd, uint64_t address, uint64_t count,
                        bool writing)
{
    if (count > 1024)
        return -EINVAL;
    int64_t total = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t vec[2];
        int error = guest_read(guest, vec, address + i * sizeof(vec), sizeof(vec));
        if (error)
            return total ? total : error;
        int64_t completed = file_io(guest, fd, vec[0], vec[1], writing, false, 0);
        if (completed < 0)
            return total ? total : completed;
        total += completed;
        if ((uint64_t)completed != vec[1])
            break;
    }
    return total;
}

static int64_t file_seek(struct guest *guest, int fd, int64_t offset, int whence)
{
    struct file *file = get_file(guest, fd);
    if (!file)
        return -EBADF;
    if (file->resolver)
        return -ESPIPE;
    if (file->host >= 0) {
        off_t result = lseek(file->host, offset, whence);
        return result == -1 ? -errno : result;
    }
    struct file_state *state = file->state;
    int error = lock_state(state);
    if (error)
        return error;
    int64_t base = 0, target;
    if (whence == SEEK_CUR) {
        base = state->offset;
    } else if (whence == SEEK_END) {
        struct node node;
        error = volume_fstat(&guest->volume, file->inode, &node);
        if (!error)
            base = node.size;
    } else if (whence != SEEK_SET) {
        error = -EINVAL;
    }
    if (!error && (__builtin_add_overflow(base, offset, &target) || target < 0))
        error = -EINVAL;
    if (!error)
        state->offset = target;
    pthread_mutex_unlock(&state->lock);
    return error ? error : target;
}

struct guest_stat {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad;
    uint64_t rdev;
    int64_t size, blocksize, blocks;
    int64_t access[2], modify[2], change[2];
    uint64_t reserved[3];
};

static int file_stat(struct guest *guest, int fd, uint64_t path_addr, uint64_t dest, int flags)
{
    struct guest_stat value = {0};
    struct node node;
    int error;
    if (path_addr) {
        char path[XJ_PATH];
        char first;
        error = guest_read(guest, &first, path_addr, 1);
        if (error)
            return error;
        if (!first && (flags & AT_EMPTY_PATH))
            return file_stat(guest, fd, 0, dest, 0);
        error = guest_path(guest, fd, path_addr, path);
        if (!error)
            error = volume_stat(&guest->volume, path, &node);
    } else if (fd == AT_FDCWD) {
        error = volume_stat(&guest->volume, guest->cwd, &node);
    } else {
        struct file *file = get_file(guest, fd);
        if (!file)
            return -EBADF;
        if (file->host >= 0) {
            struct stat st;
            if (fstat(file->host, &st) == -1)
                return -errno;
            value.mode = st.st_mode;
            value.nlink = st.st_nlink;
            value.size = st.st_size;
            value.blocksize = XJ_PAGE;
            return guest_write(guest, dest, &value, sizeof(value));
        }
        error = volume_fstat(&guest->volume, file->inode, &node);
    }
    if (error)
        return error;

    value.dev = 1;
    value.ino = (uint64_t)node.id;
    value.mode = node.mode;
    value.nlink = S_ISDIR(node.mode) ? 2 : 1;
    value.size = S_ISDIR(node.mode) ? XJ_PAGE : node.size;
    value.blocksize = XJ_PAGE;
    value.blocks = (value.size + 511) / 512;
    value.access[0] = node.access.tv_sec;
    value.access[1] = node.access.tv_nsec;
    value.modify[0] = node.modify.tv_sec;
    value.modify[1] = node.modify.tv_nsec;
    value.change[0] = node.change.tv_sec;
    value.change[1] = node.change.tv_nsec;
    return guest_write(guest, dest, &value, sizeof(value));
}

static int file_set_times(struct guest *guest, int fd, uint64_t path_addr,
                          uint64_t times_addr, uint64_t flags)
{
    if (flags & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW))
        return -EINVAL;

    struct timespec times[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    if (times_addr) {
        int error = guest_read(guest, times, times_addr, sizeof(times));
        if (error)
            return error;
    }
    for (size_t i = 0; i < 2; i++) {
        long nanos = times[i].tv_nsec;
        if (nanos != UTIME_NOW && nanos != UTIME_OMIT && (nanos < 0 || nanos >= 1000000000))
            return -EINVAL;
    }
    if (times[0].tv_nsec == UTIME_OMIT && times[1].tv_nsec == UTIME_OMIT)
        return 0;

    struct node node;
    int error;
    char first = 0;
    if (path_addr) {
        error = guest_read(guest, &first, path_addr, 1);
        if (error)
            return error;
        if (!first && !(flags & AT_EMPTY_PATH))
            return -ENOENT;
    } else if (flags || fd == AT_FDCWD) {
        return flags ? -EINVAL : -EFAULT;
    }

    if (first) {
        char path[XJ_PATH];
        error = guest_path(guest, fd, path_addr, path);
        if (!error)
            error = volume_stat(&guest->volume, path, &node);
    } else if (fd == AT_FDCWD) {
        error = volume_stat(&guest->volume, guest->cwd, &node);
    } else {
        struct file *file = get_file(guest, fd);
        if (!file)
            return -EBADF;
        if (!file->inode)
            return -EOPNOTSUPP;
        return volume_set_times(&guest->volume, file->inode, times);
    }
    return error ? error : volume_set_times(&guest->volume, node.id, times);
}

static int dup_fd(struct guest *guest, int fd, int requested, int first, int flags)
{
    struct file *file = get_file(guest, fd);
    if (!file || first < 0 || first >= XJ_FDS || requested >= XJ_FDS)
        return -EBADF;
    int copy = requested < 0 ? new_fd(guest, first) : requested;
    if (copy < 0 || copy == fd)
        return copy;
    fd_close(guest, copy);
    file->refs++;
    guest->fds[copy] = (struct fd_entry){file, flags};
    return copy;
}

static int64_t fd_status(struct file *file, bool set, int value)
{
    const int mask = O_APPEND | O_NONBLOCK;
    if (file->host >= 0) {
        int result = set ? fcntl(file->host, F_SETFL, value & mask) : fcntl(file->host, F_GETFL);
        return result < 0 ? -errno : set ? 0 : (file->flags & ~mask) | (result & mask);
    }
    struct file_state *state = file->state;
    int error = lock_state(state);
    if (error)
        return error;
    if (set)
        state->status = value & mask;
    int result = (file->flags & ~mask) | state->status;
    pthread_mutex_unlock(&state->lock);
    return set ? 0 : result;
}

static int64_t fd_control(struct guest *guest, int fd, int command, int value)
{
    struct file *file = get_file(guest, fd);
    if (!file)
        return -EBADF;
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        return dup_fd(guest, fd, -1, value, command == F_DUPFD_CLOEXEC ? FD_CLOEXEC : 0);
    case F_GETFL:
    case F_SETFL:
        return fd_status(file, command == F_SETFL, value);
    case F_GETFD:
        return guest->fds[fd].flags;
    case F_SETFD:
        guest->fds[fd].flags = value & FD_CLOEXEC;
        return 0;
    case F_ADD_SEALS: case F_GET_SEALS: {
        if (!file->memfd)
            return -EINVAL;
        int result = fcntl(file->host, command, value);
        return result < 0 ? -errno : result;
    }
    default:
        return -EINVAL;
    }
}

static int create_memfd(struct guest *guest, uint64_t name_address, uint64_t flags)
{
    if (flags & ~(uint64_t)(MFD_CLOEXEC | MFD_ALLOW_SEALING))
        return -EINVAL;
    char name[250];
    int error = guest_string(guest, name_address, name, sizeof(name));
    if (error)
        return error == -ENAMETOOLONG ? -EINVAL : error;
    int host = memfd_create(name, (unsigned)flags | MFD_CLOEXEC);
    if (host < 0)
        return -errno;
    int fd = fd_add(guest, host, 0, O_RDWR | ((flags & MFD_CLOEXEC) ? O_CLOEXEC : 0));
    if (fd >= 0)
        guest->fds[fd].file->memfd = true;
    return fd;
}

static int fd_allocate(struct guest *guest, struct file *file, uint64_t mode, int64_t offset, int64_t length)
{
    if (!file || (file->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    if (offset < 0 || length <= 0)
        return -EINVAL;
    if (length > INT64_MAX - offset)
        return -EFBIG;
    if (file->memfd) {
        if (mode > INT_MAX)
            return -EOPNOTSUPP;
        return fallocate(file->host, (int)mode, offset, length) < 0 ? -errno : 0;
    }
    if (!file->inode)
        return -ENODEV;
    if (mode)
        return -EOPNOTSUPP;
    return volume_allocate(&guest->volume, file->inode, offset + length);
}

static int pipe_fds(struct guest *guest, uint64_t dest, int flags)
{
    if (flags & ~(O_NONBLOCK | O_CLOEXEC))
        return -EINVAL;
    int pipes[2];
    if (pipe2(pipes, flags | O_CLOEXEC) == -1)
        return -errno;
    int translation[2];
    translation[0] = fd_add(guest, pipes[0], 0, flags | O_RDONLY);
    translation[1] = fd_add(guest, pipes[1], 0, flags | O_WRONLY);
    int error = translation[0] < 0 ? translation[0] : translation[1] < 0 ? translation[1]
        : guest_write(guest, dest, translation, sizeof(translation));
    if (error) {
        fd_close(guest, translation[0]);
        fd_close(guest, translation[1]);
    }
    return error;
}

static int wait_fds(struct guest *guest, struct pollfd guests[], size_t count,
                    const struct timespec *timeout)
{
    struct pollfd *hosts = calloc(count ? count : 1, sizeof(*hosts));
    if (!hosts)
        return -ENOMEM;
    int ready = 0;
    for (size_t i = 0; i < count; i++) {
        struct file *file = get_file(guest, guests[i].fd);
        hosts[i].fd = file ? file->host : -1;
        hosts[i].events = guests[i].events;
        guests[i].revents = 0;
        if (guests[i].fd >= 0) {
            if (!file)
                guests[i].revents = POLLNVAL;
            else if (file->host < 0)
                guests[i].revents = guests[i].events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
        }
        ready += guests[i].revents != 0;
    }

    const struct timespec no_wait = {0};
    int result = ppoll(hosts, count, ready ? &no_wait : timeout, NULL);
    if (result < 0) {
        result = -errno;
    } else {
        for (size_t i = 0; i < count; i++)
            guests[i].revents |= hosts[i].revents;
        result += ready;
    }
    free(hosts);
    return result;
}

static int poll_guest_fds(struct guest *guest, uint64_t address, uint64_t count,
                          const struct timespec *duration)
{
    if (count > XJ_FDS)
        return -EINVAL;
    struct pollfd fds[XJ_FDS];
    size_t bytes = count * sizeof(*fds);
    int error = guest_read(guest, fds, address, bytes);
    if (error)
        return error;
    int result = wait_fds(guest, fds, count, duration);
    if (result < 0)
        return result;
    error = guest_write(guest, address, fds, bytes);
    return error ? error : result;
}

static int ppoll_guest_fds(struct guest *guest, const uint64_t a[6])
{
    if (a[1] > XJ_FDS)
        return -EINVAL;
    struct timespec left = {0}, start = {0};
    if (a[2]) {
        int error = guest_read(guest, &left, a[2], sizeof(left));
        if (!error)
            error = guest_check(guest, a[2], sizeof(left), PROT_WRITE);
        if (error)
            return error;
        if (left.tv_sec < 0 || left.tv_nsec < 0 || left.tv_nsec >= 1000000000)
            return -EINVAL;
        if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
            return -errno;
    }

    struct pollfd fds[XJ_FDS];
    size_t bytes = a[1] * sizeof(*fds);
    int result = guest_read(guest, fds, a[0], bytes);
    if (!result)
        result = guest_check(guest, a[0], bytes, PROT_WRITE);
    uint64_t saved = 0;
    if (!result && a[3])
        result = guest_signal_wait_mask(guest, a[3], a[4], &saved);
    if (result)
        return result;

    for (;;) {
        struct timespec interval = {0, 1000000};
        if (a[2] && !left.tv_sec && left.tv_nsec < interval.tv_nsec)
            interval = left;
        bool interrupted = guest_signals_interrupting(guest, guest->cpu);
        if (interrupted)
            interval = (struct timespec){0};
        result = wait_fds(guest, fds, a[1], &interval);
        if (result <= 0 && (interrupted || guest_signals_interrupting(guest, guest->cpu)))
            result = -EINTR;
        else if (result == -EINTR)
            result = 0;

        if (a[2]) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
                result = -errno;
                break;
            }
            left.tv_sec -= now.tv_sec - start.tv_sec;
            left.tv_nsec -= now.tv_nsec - start.tv_nsec;
            if (left.tv_nsec < 0) {
                left.tv_sec--;
                left.tv_nsec += 1000000000;
            } else if (left.tv_nsec >= 1000000000) {
                left.tv_sec++;
                left.tv_nsec -= 1000000000;
            }
            if (left.tv_sec < 0)
                left = (struct timespec){0};
            start = now;
        }
        if (result || (a[2] && !left.tv_sec && !left.tv_nsec))
            break;
        threads_run(guest);
    }
    if (a[3])
        guest_signal_finish_wait(guest, saved, result == -EINTR);
    if (a[2] && (result >= 0 || result == -EINTR)) {
        int error = guest_write(guest, a[2], &left, sizeof(left));
        if (error)
            return error;
    }
    if (result < 0)
        return result;
    int error = guest_write(guest, a[0], fds, bytes);
    return error ? error : result;
}

static int select_fds(struct guest *guest, const uint64_t args[6])
{
    int limit = (int)args[0];
    if (limit < 0 || limit > FD_SETSIZE)
        return -EINVAL;

    const short requested[] = {POLLRDNORM | POLLRDBAND | POLLIN,
                               POLLWRNORM | POLLWRBAND | POLLOUT, POLLPRI};
    const short ready[] = {requested[0] | POLLHUP | POLLERR, requested[1] | POLLERR,
                           requested[2]};
    fd_set inputs[3] = {0}, outputs[3] = {0};
    size_t words = ((size_t)limit + 63) / 64;
    size_t bytes = words * sizeof(uint64_t);
    for (size_t set = 0; set < 3; set++) {
        if (!args[set + 1])
            continue;
        int error = guest_read(guest, &inputs[set], args[set + 1], bytes);
        if (!error)
            error = guest_check(guest, args[set + 1], bytes, PROT_WRITE);
        if (error)
            return error;
    }

    struct pollfd fds[FD_SETSIZE];
    size_t count = 0;
    for (int fd = 0; fd < limit; fd++) {
        short events = 0;
        for (size_t set = 0; set < 3; set++)
            if (FD_ISSET(fd, &inputs[set]))
                events |= requested[set];
        if (events) {
            if (!get_file(guest, fd))
                return -EBADF;
            fds[count++] = (struct pollfd){.fd = fd, .events = events};
        }
    }

    struct timeval timeout;
    struct timespec duration, start;
    if (args[4]) {
        int error = guest_read(guest, &timeout, args[4], sizeof(timeout));
        if (!error)
            error = guest_check(guest, args[4], sizeof(timeout), PROT_WRITE);
        if (error)
            return error;
        if (timeout.tv_sec < 0 || timeout.tv_usec < 0 || timeout.tv_usec >= 1000000)
            return -EINVAL;
        duration = (struct timespec){timeout.tv_sec, timeout.tv_usec * 1000L};
        if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
            return -errno;
    }

    int result = wait_fds(guest, fds, count, args[4] ? &duration : NULL);
    if (args[4] && (result >= 0 || result == -EINTR)) {
        struct timespec end;
        if (clock_gettime(CLOCK_MONOTONIC, &end) < 0)
            return -errno;
        timeout.tv_sec = duration.tv_sec - (end.tv_sec - start.tv_sec);
        long nanos = duration.tv_nsec - (end.tv_nsec - start.tv_nsec);
        if (nanos < 0) {
            timeout.tv_sec--;
            nanos += 1000000000;
        } else if (nanos >= 1000000000) {
            timeout.tv_sec++;
            nanos -= 1000000000;
        }
        timeout.tv_usec = nanos / 1000;
        if (!result || timeout.tv_sec < 0)
            timeout = (struct timeval){0};
        int error = guest_write(guest, args[4], &timeout, sizeof(timeout));
        if (error)
            return error;
    }
    if (result < 0)
        return result;

    int bits = 0;
    for (size_t i = 0; i < count; i++) {
        if (fds[i].revents & POLLNVAL)
            return -EBADF;
        for (size_t set = 0; set < 3; set++) {
            if (FD_ISSET(fds[i].fd, &inputs[set]) && (fds[i].revents & ready[set])) {
                FD_SET(fds[i].fd, &outputs[set]);
                bits++;
            }
        }
    }
    for (size_t set = 0; set < 3; set++) {
        if (args[set + 1]) {
            int error = guest_write(guest, args[set + 1], &outputs[set], bytes);
            if (error)
                return error;
        }
    }
    return bits;
}

struct directory_buffer {
    unsigned char *data;
    size_t length, capacity;
    int64_t at, consumed;
};

static int add_dirent(void *context, const char *name, const struct node *node)
{
    struct directory_buffer *buffer = context;
    if (buffer->consumed < buffer->at) {
        buffer->consumed++;
        return 0;
    }
    size_t name_size = strlen(name) + 1;
    const size_t header = offsetof(struct dirent, d_name);
    uint16_t bytes = (uint16_t)((header + name_size + 7) & ~(size_t)7);
    if (bytes > buffer->capacity - buffer->length)
        return 1;
    unsigned char *out = buffer->data + buffer->length;
    uint64_t next = (uint64_t)++buffer->consumed;
    memset(out, 0, bytes);
    memcpy(out, &node->id, 8);
    memcpy(out + 8, &next, 8);
    memcpy(out + 16, &bytes, 2);
    out[offsetof(struct dirent, d_type)] = S_ISDIR(node->mode) ? DT_DIR : DT_REG;
    memcpy(out + header, name, name_size);
    buffer->length += bytes;
    return 0;
}

static int64_t dirents(struct guest *guest, int fd, uint64_t dest, uint64_t size)
{
    struct file *file = get_file(guest, fd);
    if (!file || !file->inode)
        return -EBADF;
    struct node node;
    int error = volume_fstat(&guest->volume, file->inode, &node);
    if (error || !S_ISDIR(node.mode))
        return error ? error : -ENOTDIR;
    char path[XJ_PATH];
    if ((error = volume_fdpath(&guest->volume, file->inode, path)))
        return error;

    struct directory_buffer buffer = {.capacity = size < 65536 ? size : 65536};
    buffer.data = malloc(buffer.capacity ? buffer.capacity : 1);
    if (!buffer.data)
        return -ENOMEM;
    struct file_state *state = file->state;
    error = lock_state(state);
    if (error) {
        free(buffer.data);
        return error;
    }
    buffer.at = state->offset;
    error = add_dirent(&buffer, ".", &node);
    if (!error)
        error = add_dirent(&buffer, "..", &node);
    if (!error)
        error = volume_list(&guest->volume, path, add_dirent, &buffer);
    if (error == 1)
        error = buffer.length ? 0 : -EINVAL;
    if (!error)
        error = guest_write(guest, dest, buffer.data, buffer.length);
    if (!error)
        state->offset = buffer.consumed;
    pthread_mutex_unlock(&state->lock);
    free(buffer.data);
    return error ? error : (int64_t)buffer.length;
}

static int do_ioctl(struct guest *guest, int fd, uint64_t cmd, uint64_t dest)
{
    int host = fd_host(guest, fd);
    if (!get_file(guest, fd))
        return -EBADF;
    if (host < 0)
        return -ENOTTY;
    if (cmd == 0x5401) { // TCGETS uses the 36-byte x86-64 kernel layout.
        struct termios current;
        if (tcgetattr(host, &current) != 0)
            return -errno;
        struct {
            uint32_t flags[4];
            unsigned char discipline, cc[19];
        } out = {{current.c_iflag, current.c_oflag, current.c_cflag, current.c_lflag}, 0, {0}};
        memcpy(out.cc, current.c_cc, sizeof(out.cc));
        return guest_write(guest, dest, &out, sizeof(out));
    }
    if (cmd == 0x5413) { // TIOCGWINSZ
        struct winsize size;
        if (ioctl(host, TIOCGWINSZ, &size) == -1)
            return -errno;
        return guest_write(guest, dest, &size, sizeof(size));
    }
    return -ENOTTY;
}

static int path_change(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    bool relative = number >= 257 && number <= 439;
    int fd = relative ? (int)a[0] : AT_FDCWD;
    uint64_t addr = a[relative];
    uint64_t arg = a[relative + 1];
    char path[XJ_PATH], target[XJ_PATH];
    int error = guest_path(guest, fd, addr, path);
    if (error)
        return error;
    struct node node;

    switch (number) {
    case 83:
    case 258:
        return volume_create(&guest->volume, path,
                             S_IFDIR | ((unsigned)arg & 0777 & ~guest->file_mask), true, &node);
    case 84:
    case 87:
    case 263:
        return volume_remove(&guest->volume, path, number == 84 || (number == 263 && arg == AT_REMOVEDIR));
    case 82:
    case 264:
    case 316:
        if (number == 316 && a[4])
            return -EINVAL;
        error = guest_path(guest, relative ? (int)a[2] : AT_FDCWD, a[relative ? 3 : 1], target);
        return error ? error : volume_rename(&guest->volume, path, target);
    default:
        break;
    }

    error = volume_stat(&guest->volume, path, &node);
    if (error)
        return error;
    switch (number) {
    case 21:
    case 269:
    case 439:
        return (arg & ~7) ? -EINVAL : ((node.mode & (arg << 6)) == (arg << 6) ? 0 : -EACCES);
    case 76:
        return volume_resize(&guest->volume, node.id, (int64_t)arg);
    case 80:
        if (!S_ISDIR(node.mode))
            return -ENOTDIR;
        strcpy(guest->cwd, path);
        return 0;
    case 90:
    case 268:
        return volume_mode(&guest->volume, node.id, (unsigned)arg);
    case 89:
    case 267:
        return -EINVAL;
    default:
        return -ENOSYS;
    }
}

int64_t file_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    int fd = (int)a[0];
    struct file *file = get_file(guest, fd);
    switch (number) {
    case 0:
    case 1:
    case 17:
    case 18:
        return file_io(guest, fd, a[1], a[2], number == 1 || number == 18, number >= 17, (int64_t)a[3]);
    case 2:
        return open_file(guest, AT_FDCWD, a[0], (int)a[1], (unsigned)a[2]);
    case 3:
        return fd_close(guest, fd);
    case 4:
    case 6:
        return a[0] ? file_stat(guest, AT_FDCWD, a[0], a[1], 0) : -EFAULT;
    case 5:
        return fd == AT_FDCWD ? -EBADF : file_stat(guest, fd, 0, a[1], 0);
    case 7: {
        int timeout = (int)a[2];
        struct timespec duration = {timeout / 1000, (timeout % 1000) * 1000000L};
        return poll_guest_fds(guest, a[0], a[1], timeout < 0 ? NULL : &duration);
    }
    case 271:
        return ppoll_guest_fds(guest, a);
    case 8:
        return file_seek(guest, fd, (int64_t)a[1], (int)a[2]);
    case 16:
        return do_ioctl(guest, fd, a[1], a[2]);
    case 19:
    case 20:
        return file_iov(guest, fd, a[1], a[2], number == 20);
    case 22:
    case 293:
        return pipe_fds(guest, a[0], number == 22 ? 0 : (int)a[1]);
    case 23:
        return select_fds(guest, a);
    case 32:
        return dup_fd(guest, fd, -1, 0, 0);
    case 33:
    case 292:
        if ((int)a[1] < 0)
            return -EBADF;
        if (number == 292 && (fd == (int)a[1] || (a[2] & ~O_CLOEXEC)))
            return -EINVAL;
        return dup_fd(guest, fd, (int)a[1], 0, a[2] & O_CLOEXEC ? FD_CLOEXEC : 0);
    case 72:
        return fd_control(guest, fd, (int)a[1], (int)a[2]);
    case 74:
    case 75:
    case 221:
        return file ? 0 : -EBADF;
    case 77:
        if (file && file->memfd)
            return ftruncate(file->host, (off_t)a[1]) < 0 ? -errno : 0;
        return file && file->inode ? volume_resize(&guest->volume, file->inode, (int64_t)a[1]) : -EBADF;
    case 78:
    case 217:
        return dirents(guest, fd, a[1], a[2]);
    case 79:
        if (strlen(guest->cwd) >= a[1])
            return -ERANGE;
        {
            size_t size = strlen(guest->cwd) + 1;
            int error = guest_write(guest, a[0], guest->cwd, size);
            return error ? error : (int64_t)size;
        }
    case 81:
        if (!file || !file->inode)
            return -EBADF;
        {
            struct node node;
            int error = volume_fstat(&guest->volume, file->inode, &node);
            if (!error)
                error = S_ISDIR(node.mode) ? volume_fdpath(&guest->volume, file->inode, guest->cwd)
                                          : -ENOTDIR;
            return error;
        }
    case 85:
        return open_file(guest, AT_FDCWD, a[0], O_WRONLY | O_CREAT | O_TRUNC, (unsigned)a[1]);
    case 91:
        return file && file->inode ? volume_mode(&guest->volume, file->inode, (unsigned)a[1]) : -EBADF;
    case 257:
        return open_file(guest, fd, a[1], (int)a[2], (unsigned)a[3]);
    case 262:
        return a[1] ? file_stat(guest, fd, a[1], a[2], (int)a[3]) : -EFAULT;
    case 280:
        return file_set_times(guest, fd, a[1], a[2], a[3]);
    case 285:
        return fd_allocate(guest, file, a[1], (int64_t)a[2], (int64_t)a[3]);
    case 319:
        return create_memfd(guest, a[0], a[1]);
    case 21: case 76: case 80: case 82: case 83: case 84: case 87: case 89: case 90:
    case 258: case 263: case 264: case 267: case 268: case 269: case 316: case 439:
        return path_change(guest, number, a);
    default:
        return XJ_UNHANDLED;
    }
}
