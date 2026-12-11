// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#undef errno
extern int errno;
uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int vdprintf(int fd, const char *format, va_list args);

enum { STREAM_READ = 2, STREAM_WRITE = 4, STREAM_APPEND = 8, STREAM_UPDATE = 16 };
enum { INPUT_BUFFER_SIZE = 8192, STREAM_EOF = -1 };

typedef struct {
    // Public x86-64 XAPI FILE layout.
    int fd;
    unsigned mode, file_size;
    unsigned char *buffer;
    unsigned buffer_size, position;
    unsigned char eof, read_flag;
    char *name;

    size_t cursor, used;
    unsigned pushback;
    bool failed, regular, allocated;
    _Atomic uint32_t lock;
} FILE;

_Static_assert(offsetof(FILE, buffer) == 16 && offsetof(FILE, eof) == 32 &&
               offsetof(FILE, name) == 40 && offsetof(FILE, cursor) == 48, "XAPI FILE layout");

static unsigned char console_buffer[INPUT_BUFFER_SIZE];
static FILE console_in = {.fd = 0, .mode = STREAM_READ, .buffer = console_buffer,
                          .buffer_size = sizeof(console_buffer), .name = "stdin"};
static FILE console_out = {.fd = 1, .mode = STREAM_WRITE, .name = "stdout"};
static FILE console_error = {.fd = 2, .mode = STREAM_WRITE, .name = "stderr"};
FILE *stdin = &console_in;
FILE *stdout = &console_out;
FILE *stderr = &console_error;

static void lock_stream(FILE *stream)
{
    uint32_t unlocked = 0;
    if (atomic_compare_exchange_strong_explicit(&stream->lock, &unlocked, 1,
                                                 memory_order_acquire, memory_order_relaxed))
        return;
    while (atomic_exchange_explicit(&stream->lock, 2, memory_order_acquire))
        enter_syscall(202, (uintptr_t)&stream->lock, FUTEX_WAIT_PRIVATE, 2, 0, 0, 0);
}

static void unlock_stream(FILE *stream)
{
    if (atomic_exchange_explicit(&stream->lock, 0, memory_order_release) == 2)
        enter_syscall(202, (uintptr_t)&stream->lock, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
}

static int open_mode(const char *text, unsigned *mode)
{
    int flags;
    switch (*text++) {
    case 'r': *mode = STREAM_READ; flags = O_RDONLY; break;
    case 'w': *mode = STREAM_WRITE; flags = O_WRONLY | O_CREAT | O_TRUNC; break;
    case 'a': *mode = STREAM_APPEND; flags = O_WRONLY | O_CREAT | O_APPEND; break;
    default: return -1;
    }
    for (; *text; text++) {
        switch (*text) {
        case '+': *mode |= STREAM_UPDATE; flags = (flags & ~O_ACCMODE) | O_RDWR; break;
        case 'b': break;
        case 'e': flags |= O_CLOEXEC; break;
        case 'x':
            if (!(flags & O_CREAT))
                return -1;
            flags |= O_EXCL;
            break;
        default: return -1;
        }
    }
    return flags;
}

FILE *fopen(const char *path, const char *text)
{
    unsigned mode;
    int flags = open_mode(text, &mode);
    if (flags < 0) {
        errno = EINVAL;
        return NULL;
    }
    size_t capacity = (flags & O_ACCMODE) == O_WRONLY ? 0 : INPUT_BUFFER_SIZE;
    size_t name_length = strlen(path) + 1;
    FILE *stream = calloc(1, sizeof(*stream) + capacity + name_length);
    if (!stream)
        return NULL;
    int fd = open(path, flags, 0666);
    if (fd < 0) {
        free(stream);
        return NULL;
    }
    stream->fd = fd;
    stream->mode = mode;
    stream->allocated = true;
    stream->buffer_size = capacity;
    stream->buffer = capacity ? (unsigned char *)(stream + 1) : NULL;
    stream->name = (char *)(stream + 1) + capacity;
    memcpy(stream->name, path, name_length);
    struct stat status;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode)) {
        stream->regular = true;
        stream->file_size = status.st_size > UINT_MAX ? UINT_MAX : (unsigned)status.st_size;
    }
    return stream;
}

int fclose(FILE *stream)
{
    lock_stream(stream);
    int result = close(stream->fd);
    stream->fd = -1;
    unlock_stream(stream);
    if (stream->allocated)
        free(stream);
    return result;
}

int feof(FILE *stream)
{
    lock_stream(stream);
    int result = stream->eof;
    unlock_stream(stream);
    return result;
}

int ferror(FILE *stream)
{
    lock_stream(stream);
    int result = stream->failed;
    unlock_stream(stream);
    return result;
}

void clearerr(FILE *stream)
{
    lock_stream(stream);
    stream->eof = stream->failed = false;
    unlock_stream(stream);
}

int fileno(FILE *stream)
{
    lock_stream(stream);
    int fd = stream->fd;
    if (fd < 0)
        errno = EBADF;
    unlock_stream(stream);
    return fd;
}

static size_t lookahead(const FILE *stream)
{
    return stream->used - stream->cursor + (stream->pushback != 0);
}

static void discard_lookahead(FILE *stream)
{
    stream->cursor = stream->used = stream->pushback = 0;
    stream->read_flag = 0;
}

static int sync_input(FILE *stream)
{
    size_t extra = lookahead(stream);
    if (!extra)
        return 0;
    if (lseek(stream->fd, -(off_t)extra, SEEK_CUR) < 0)
        return -1;
    discard_lookahead(stream);
    return 0;
}

int fflush(FILE *stream)
{
    if (!stream)
        return 0;
    lock_stream(stream);
    int result = sync_input(stream);
    unlock_stream(stream);
    return result;
}

int fseek(FILE *stream, int offset, int whence)
{
    lock_stream(stream);
    off_t adjusted = offset;
    if (whence == SEEK_CUR)
        adjusted -= (off_t)lookahead(stream);
    off_t position = lseek(stream->fd, adjusted, whence);
    if (position >= 0) {
        discard_lookahead(stream);
        stream->position = position > UINT_MAX ? UINT_MAX : (unsigned)position;
        stream->eof = false;
    }
    unlock_stream(stream);
    return position < 0 ? -1 : 0;
}

long ftell(FILE *stream)
{
    lock_stream(stream);
    off_t position = lseek(stream->fd, 0, SEEK_CUR);
    size_t extra = lookahead(stream);
    if (position >= 0 && (uint64_t)position < extra) {
        errno = EINVAL;
        position = -1;
    }
    unlock_stream(stream);
    return position < 0 ? -1 : position - (off_t)extra;
}

static size_t stream_read(FILE *stream, unsigned char *out, size_t total)
{
    if (stream->fd < 0 || !(stream->mode & (STREAM_READ | STREAM_UPDATE))) {
        stream->failed = true;
        errno = EBADF;
        return 0;
    }
    size_t done = 0;
    if (stream->pushback) {
        out[done++] = stream->pushback - 1;
        stream->pushback = 0;
    }
    while (done < total && !stream->eof) {
        size_t left = total - done;
        size_t ready = stream->used - stream->cursor;
        if (ready) {
            size_t count = ready < left ? ready : left;
            memcpy(out + done, stream->buffer + stream->cursor, count);
            stream->cursor += count;
            done += count;
            continue;
        }
        bool fill = left < stream->buffer_size;
        ssize_t count = read(stream->fd, fill ? stream->buffer : out + done,
                             fill ? stream->buffer_size : left);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            stream->eof = count == 0;
            stream->failed |= count < 0;
            break;
        }
        if (fill) {
            stream->cursor = 0;
            stream->used = count;
        } else {
            done += count;
        }
    }
    stream->read_flag = stream->cursor < stream->used;
    stream->position += done > UINT_MAX - stream->position ? UINT_MAX - stream->position : done;
    return done;
}

size_t fread(void *out, size_t size, size_t count, FILE *stream)
{
    if (!size || !count)
        return 0;
    lock_stream(stream);
    size_t bytes, done = 0;
    if (__builtin_mul_overflow(size, count, &bytes)) {
        errno = EOVERFLOW;
        stream->failed = true;
    } else {
        done = stream_read(stream, out, bytes);
    }
    unlock_stream(stream);
    return done / size;
}

int fgetc(FILE *stream)
{
    unsigned char byte;
    return fread(&byte, 1, 1, stream) ? byte : STREAM_EOF;
}

char *fgets(char *out, int size, FILE *stream)
{
    if (size <= 0) {
        errno = EINVAL;
        return NULL;
    }
    lock_stream(stream);
    int length = 0;
    while (length < size - 1 && stream_read(stream, (unsigned char *)out + length, 1)) {
        if (out[length++] == '\n')
            break;
    }
    bool complete = length || size == 1;
    if (complete)
        out[length] = 0;
    unlock_stream(stream);
    return complete ? out : NULL;
}

int ungetc(int value, FILE *stream)
{
    if (value == STREAM_EOF)
        return STREAM_EOF;
    lock_stream(stream);
    int byte = STREAM_EOF;
    if (stream->fd >= 0 && (stream->mode & (STREAM_READ | STREAM_UPDATE)) && !stream->pushback) {
        byte = (unsigned char)value;
        stream->pushback = (unsigned)byte + 1;
        stream->eof = false;
        if (stream->position)
            stream->position--;
    }
    unlock_stream(stream);
    return byte;
}

static int prepare_write(FILE *stream)
{
    if (stream->fd < 0 || !(stream->mode & (STREAM_WRITE | STREAM_APPEND | STREAM_UPDATE))) {
        errno = EBADF;
        return -1;
    }
    return sync_input(stream);
}

static void record_write(FILE *stream, size_t bytes)
{
    if (stream->regular) {
        off_t position = lseek(stream->fd, 0, SEEK_CUR);
        if (position >= 0)
            stream->position = position > UINT_MAX ? UINT_MAX : (unsigned)position;
        if (stream->position > stream->file_size)
            stream->file_size = stream->position;
    } else {
        stream->position += bytes > UINT_MAX - stream->position ? UINT_MAX - stream->position : bytes;
    }
}

size_t fwrite(const void *data, size_t size, size_t count, FILE *stream)
{
    if (!size || !count)
        return 0;
    lock_stream(stream);
    size_t total, done = 0;
    if (__builtin_mul_overflow(size, count, &total)) {
        errno = EOVERFLOW;
        stream->failed = true;
    } else if (prepare_write(stream)) {
        stream->failed = true;
    } else {
        const unsigned char *bytes = data;
        while (done < total) {
            ssize_t written = write(stream->fd, bytes + done, total - done);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0) {
                if (!written)
                    errno = EIO;
                stream->failed = true;
                break;
            }
            done += written;
        }
        record_write(stream, done);
    }
    unlock_stream(stream);
    return done / size;
}

int fputc(int value, FILE *stream)
{
    unsigned char byte = value;
    return fwrite(&byte, 1, 1, stream) ? byte : STREAM_EOF;
}

int fputs(const char *text, FILE *stream)
{
    size_t size = strlen(text);
    return fwrite(text, 1, size, stream) == size ? 0 : STREAM_EOF;
}

int vfprintf(FILE *stream, const char *format, va_list args)
{
    lock_stream(stream);
    int count = prepare_write(stream) ? -1 : vdprintf(stream->fd, format, args);
    if (count < 0)
        stream->failed = true;
    else
        record_write(stream, count);
    unlock_stream(stream);
    return count;
}

int fprintf(FILE *stream, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vfprintf(stream, format, args);
    va_end(args);
    return result;
}

int vprintf(const char *format, va_list args)
{
    return vfprintf(stdout, format, args);
}

int printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vprintf(format, args);
    va_end(args);
    return result;
}
