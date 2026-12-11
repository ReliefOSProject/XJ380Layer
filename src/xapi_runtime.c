// SPDX-License-Identifier: Apache-2.0
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

/* These names are ELF exports even if the build headers provide macros. */
#undef strchr
#undef strrchr
#undef memchr
#undef errno
int errno;
char **environ;
static void (*finish_objects)(void);
static bool initialized;

uint64_t enter_syscall(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                       uint64_t d, uint64_t e, uint64_t f)
{
    register uint64_t slot4 __asm__("r10") = d;
    register uint64_t slot5 __asm__("r8") = e;
    register uint64_t slot6 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(a), "S"(b), "d"(c), "r"(slot4), "r"(slot5), "r"(slot6)
                     : "rcx", "r11", "memory");
    return number;
}

static long checked(long result)
{
    if (result < 0 && result >= -4095) {
        errno = (int)-result;
        return -1;
    }
    return result;
}

int *__errno_location(void)
{
    return &errno;
}

void __xapi_rtld_init_v1(int argc, char **argv, char **env, void (*fini)(void))
{
    (void)argc;
    (void)argv;
    if (!initialized) {
        environ = env;
        finish_objects = fini;
        initialized = true;
    }
}

_Noreturn void _exit(int status)
{
    enter_syscall(231, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

_Noreturn void _Exit(int status)
{
    _exit(status);
}

_Noreturn void exit(int status)
{
    void (*fini)(void) = finish_objects;
    finish_objects = NULL;
    if (fini)
        fini();
    _exit(status);
}

_Noreturn void __xapi_start_main(int argc, char **argv, char **env, void (*fini)(void),
                                int (*main_function)(int, char **, char **))
{
    __xapi_rtld_init_v1(argc, argv, env, fini);
    exit(main_function(argc, argv, env));
}

size_t strlen(const char *str)
{
    const char *end = str;
    while (*end)
        end++;
    return end - str;
}

size_t strnlen(const char *str, size_t max)
{
    size_t size = 0;
    while (size < max && str[size])
        size++;
    return size;
}

int memcmp(const void *left, const void *right, size_t size)
{
    const unsigned char *a = left, *b = right;
    for (size_t i = 0; i < size; i++)
        if (a[i] != b[i])
            return a[i] - b[i];
    return 0;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t size)
{
    for (size_t i = 0; i < size; i++)
        if (!a[i] || a[i] != b[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
    return 0;
}

char *strchr(const char *str, int c)
{
    for (; *str != (char)c; str++)
        if (!*str)
            return NULL;
    return (char *)str;
}

char *strrchr(const char *str, int c)
{
    const char *last = NULL;
    do {
        if (*str == (char)c)
            last = str;
    } while (*str++);
    return (char *)last;
}

void *memchr(const void *source, int byte, size_t size)
{
    const unsigned char *data = source;
    for (size_t i = 0; i < size; i++)
        if (data[i] == (unsigned char)byte)
            return (void *)(data + i);
    return NULL;
}

void *memcpy(void *dest, const void *source, size_t size)
{
    unsigned char *out = dest;
    const unsigned char *in = source;
    for (size_t i = 0; i < size; i++)
        out[i] = in[i];
    return dest;
}

void *memmove(void *dest, const void *source, size_t size)
{
    if ((uintptr_t)dest <= (uintptr_t)source)
        return memcpy(dest, source, size);
    unsigned char *out = dest;
    const unsigned char *in = source;
    while (size) {
        size--;
        out[size] = in[size];
    }
    return dest;
}

void *memset(void *dest, int value, size_t size)
{
    unsigned char *out = dest;
    for (size_t i = 0; i < size; i++)
        out[i] = (unsigned char)value;
    return dest;
}

char *strcpy(char *dest, const char *source)
{
    return memcpy(dest, source, strlen(source) + 1);
}

char *strncpy(char *dest, const char *source, size_t size)
{
    size_t length = strnlen(source, size);
    memcpy(dest, source, length);
    memset(dest + length, 0, size - length);
    return dest;
}

char *strcat(char *dest, const char *source)
{
    strcpy(dest + strlen(dest), source);
    return dest;
}

char *strdup(const char *source)
{
    size_t size = strlen(source) + 1;
    char *copy = malloc(size);
    return copy ? memcpy(copy, source, size) : NULL;
}

void *mmap(void *address, size_t bytes, int prot, int flags, int fd, off_t offset)
{
    return (void *)checked(enter_syscall(9, (uintptr_t)address, bytes, prot, flags, fd, offset));
}

int munmap(void *address, size_t bytes)
{
    return checked(enter_syscall(11, (uintptr_t)address, bytes, 0, 0, 0, 0));
}

int mprotect(void *address, size_t bytes, int prot)
{
    return checked(enter_syscall(10, (uintptr_t)address, bytes, prot, 0, 0, 0));
}

union allocation {
    size_t size;
    max_align_t alignment;
};

void *malloc(size_t size)
{
    if (!size)
        size = 1;
    if (size > PTRDIFF_MAX - sizeof(union allocation)) {
        errno = ENOMEM;
        return NULL;
    }
    union allocation *area = mmap(NULL, size + sizeof(*area), PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED)
        return NULL;
    area->size = size;
    return area + 1;
}

void free(void *pointer)
{
    if (pointer) {
        union allocation *area = (union allocation *)pointer - 1;
        int saved = errno;
        munmap(area, area->size + sizeof(*area));
        errno = saved;
    }
}

void *calloc(size_t count, size_t size)
{
    size_t bytes;
    if (__builtin_mul_overflow(count, size, &bytes)) {
        errno = ENOMEM;
        return NULL;
    }
    return malloc(bytes);
}

void *realloc(void *pointer, size_t size)
{
    if (!pointer)
        return malloc(size);
    if (!size) {
        free(pointer);
        return NULL;
    }
    union allocation *area = (union allocation *)pointer - 1;
    if (size <= area->size)
        return pointer;
    void *expanded = malloc(size);
    if (expanded) {
        memcpy(expanded, pointer, area->size);
        free(pointer);
    }
    return expanded;
}

enum { ENV_LIMIT = 4096 };
static char *managed_env[ENV_LIMIT + 1];
static char *owned_env[ENV_LIMIT];

static size_t env_index(const char *name, size_t length)
{
    size_t index = 0;
    for (; environ && index < ENV_LIMIT && environ[index]; index++)
        if (!strncmp(environ[index], name, length) && environ[index][length] == '=')
            break;
    return index;
}

char *getenv(const char *name)
{
    size_t length = strlen(name), index = env_index(name, length);
    return environ && index < ENV_LIMIT && environ[index] ? environ[index] + length + 1 : NULL;
}

static int manage_environment(void)
{
    if (environ == managed_env)
        return 0;
    size_t count = 0;
    while (environ && count < ENV_LIMIT && environ[count])
        count++;
    if (count == ENV_LIMIT && environ[count])
        return -E2BIG;
    if (count)
        memmove(managed_env, environ, count * sizeof(*environ));
    memset(owned_env, 0, sizeof(owned_env));
    managed_env[count] = NULL;
    environ = managed_env;
    return 0;
}

int setenv(const char *name, const char *value, int overwrite)
{
    if (!*name || strchr(name, '='))
        return checked(-EINVAL);
    size_t length = strlen(name), index = env_index(name, length);
    if (!overwrite && environ && index < ENV_LIMIT && environ[index])
        return 0;
    if (index >= ENV_LIMIT)
        return checked(-ENOMEM);
    size_t value_length = strlen(value), size;
    if (__builtin_add_overflow(length, value_length, &size) || size > PTRDIFF_MAX - 2)
        return checked(-ENOMEM);
    char *entry = malloc(size + 2);
    if (!entry)
        return -1;
    memcpy(entry, name, length);
    entry[length] = '=';
    memcpy(entry + length + 1, value, value_length + 1);
    int error = manage_environment();
    if (error) {
        free(entry);
        return checked(error);
    }
    if (!environ[index])
        environ[index + 1] = NULL;
    else if (environ[index] == owned_env[index])
        free(owned_env[index]);
    environ[index] = owned_env[index] = entry;
    return 0;
}

int unsetenv(const char *name)
{
    if (!*name || strchr(name, '='))
        return checked(-EINVAL);
    size_t length = strlen(name), index = env_index(name, length);
    if (!environ || index >= ENV_LIMIT || !environ[index])
        return 0;
    int error = manage_environment();
    if (error)
        return checked(error);
    if (environ[index] == owned_env[index])
        free(owned_env[index]);
    do {
        environ[index] = environ[index + 1];
        owned_env[index] = index + 1 < ENV_LIMIT ? owned_env[index + 1] : NULL;
    } while (environ[index++]);
    return 0;
}

static mode_t creation_mode(int flags, va_list args)
{
    return flags & O_CREAT ? va_arg(args, unsigned int) : 0;
}

int open(const char *path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    mode_t mode = creation_mode(flags, args);
    va_end(args);
    return checked(enter_syscall(2, (uintptr_t)path, flags, mode, 0, 0, 0));
}

int openat(int dirfd, const char *path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    mode_t mode = creation_mode(flags, args);
    va_end(args);
    return checked(enter_syscall(257, dirfd, (uintptr_t)path, flags, mode, 0, 0));
}

int creat(const char *path, mode_t mode)
{
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int close(int fd)
{
    return checked(enter_syscall(3, fd, 0, 0, 0, 0, 0));
}

int dup(int fd)
{
    return checked(enter_syscall(32, fd, 0, 0, 0, 0, 0));
}

int dup2(int fd, int replacement)
{
    return checked(enter_syscall(33, fd, replacement, 0, 0, 0, 0));
}

int pipe(int fds[2])
{
    return checked(enter_syscall(22, (uintptr_t)fds, 0, 0, 0, 0, 0));
}

int pipe2(int fds[2], int flags)
{
    return checked(enter_syscall(293, (uintptr_t)fds, flags, 0, 0, 0, 0));
}

int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    return checked(enter_syscall(7, (uintptr_t)fds, count, timeout, 0, 0, 0));
}

int select(int limit, fd_set *readable, fd_set *writable, fd_set *urgent,
           struct timeval *timeout)
{
    return checked(enter_syscall(23, limit, (uintptr_t)readable, (uintptr_t)writable,
                                 (uintptr_t)urgent, (uintptr_t)timeout, 0));
}

ssize_t read(int fd, void *buffer, size_t size)
{
    return checked(enter_syscall(0, fd, (uintptr_t)buffer, size, 0, 0, 0));
}

ssize_t write(int fd, const void *buffer, size_t size)
{
    return checked(enter_syscall(1, fd, (uintptr_t)buffer, size, 0, 0, 0));
}

ssize_t readv(int fd, const struct iovec *vectors, int count)
{
    return checked(enter_syscall(19, fd, (uintptr_t)vectors, count, 0, 0, 0));
}

ssize_t writev(int fd, const struct iovec *vectors, int count)
{
    return checked(enter_syscall(20, fd, (uintptr_t)vectors, count, 0, 0, 0));
}

off_t lseek(int fd, off_t offset, int whence)
{
    return checked(enter_syscall(8, fd, offset, whence, 0, 0, 0));
}

int fsync(int fd)
{
    return checked(enter_syscall(74, fd, 0, 0, 0, 0, 0));
}

int fdatasync(int fd)
{
    return checked(enter_syscall(75, fd, 0, 0, 0, 0, 0));
}

int stat(const char *path, struct stat *out)
{
    return checked(enter_syscall(4, (uintptr_t)path, (uintptr_t)out, 0, 0, 0, 0));
}

int lstat(const char *path, struct stat *out)
{
    return checked(enter_syscall(6, (uintptr_t)path, (uintptr_t)out, 0, 0, 0, 0));
}

int fstat(int fd, struct stat *out)
{
    return checked(enter_syscall(5, fd, (uintptr_t)out, 0, 0, 0, 0));
}

int fstatat(int dirfd, const char *path, struct stat *out, int flags)
{
    return checked(enter_syscall(262, dirfd, (uintptr_t)path, (uintptr_t)out, flags, 0, 0));
}

int chmod(const char *path, mode_t mode)
{
    return checked(enter_syscall(90, (uintptr_t)path, mode, 0, 0, 0, 0));
}

int fchmod(int fd, mode_t mode)
{
    return checked(enter_syscall(91, fd, mode, 0, 0, 0, 0));
}

int access(const char *path, int mode)
{
    return checked(enter_syscall(21, (uintptr_t)path, mode, 0, 0, 0, 0));
}

int utimensat(int fd, const char *path, const struct timespec times[2], int flags)
{
    return checked(enter_syscall(280, fd, (uintptr_t)path, (uintptr_t)times, flags, 0, 0));
}

int unlink(const char *path)
{
    return checked(enter_syscall(87, (uintptr_t)path, 0, 0, 0, 0, 0));
}

int mkdir(const char *path, mode_t mode)
{
    return checked(enter_syscall(83, (uintptr_t)path, mode, 0, 0, 0, 0));
}

int mkdirat(int dirfd, const char *path, mode_t mode)
{
    return checked(enter_syscall(258, dirfd, (uintptr_t)path, mode, 0, 0, 0));
}

int rmdir(const char *path)
{
    return checked(enter_syscall(84, (uintptr_t)path, 0, 0, 0, 0, 0));
}

int rename(const char *source, const char *destination)
{
    return checked(enter_syscall(82, (uintptr_t)source, (uintptr_t)destination, 0, 0, 0, 0));
}

int renameat(int source_fd, const char *source, int destination_fd, const char *destination)
{
    return checked(enter_syscall(264, source_fd, (uintptr_t)source, destination_fd,
                                 (uintptr_t)destination, 0, 0));
}

int chdir(const char *path)
{
    return checked(enter_syscall(80, (uintptr_t)path, 0, 0, 0, 0, 0));
}

int fchdir(int fd)
{
    return checked(enter_syscall(81, fd, 0, 0, 0, 0, 0));
}

struct __dirstream {
    int fd, position, length;
    unsigned char data[4096];
    struct dirent entry;
};

int getdents(int fd, struct dirent *entries, size_t size)
{
    return checked(enter_syscall(78, fd, (uintptr_t)entries, size, 0, 0, 0));
}

DIR *opendir(const char *path)
{
    DIR *dir = calloc(1, sizeof(*dir));
    if (!dir)
        return NULL;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        free(dir);
        return NULL;
    }
    dir->fd = fd;
    return dir;
}

struct dirent *readdir(DIR *dir)
{
    if (dir->position >= dir->length) {
        int length = checked(enter_syscall(78, dir->fd, (uintptr_t)dir->data, sizeof(dir->data), 0, 0, 0));
        if (length <= 0)
            return NULL;
        dir->position = 0;
        dir->length = length;
    }

    const size_t header = offsetof(struct dirent, d_name);
    size_t available = dir->length - dir->position;
    const unsigned char *record = dir->data + dir->position;
    uint16_t length = 0;
    if (available >= header)
        memcpy(&length, record + offsetof(struct dirent, d_reclen), sizeof(length));
    if (length <= header || length > available || length > sizeof(dir->entry) ||
        !memchr(record + header, '\0', length - header)) {
        errno = EIO;
        return NULL;
    }
    memset(&dir->entry, 0, sizeof(dir->entry));
    memcpy(&dir->entry, record, length);
    dir->position += length;
    return &dir->entry;
}

int closedir(DIR *dir)
{
    int result = close(dir->fd);
    free(dir);
    return result;
}

char *getcwd(char *buffer, size_t size)
{
    return checked(enter_syscall(79, (uintptr_t)buffer, size, 0, 0, 0, 0)) < 0 ? NULL : buffer;
}

pid_t getpid(void)
{
    return checked(enter_syscall(39, 0, 0, 0, 0, 0, 0));
}

uid_t getuid(void)
{
    return enter_syscall(102, 0, 0, 0, 0, 0, 0);
}

gid_t getgid(void)
{
    return enter_syscall(104, 0, 0, 0, 0, 0, 0);
}

uid_t geteuid(void)
{
    return enter_syscall(107, 0, 0, 0, 0, 0, 0);
}

gid_t getegid(void)
{
    return enter_syscall(108, 0, 0, 0, 0, 0, 0);
}

int getgroups(int size, gid_t list[])
{
    return checked(enter_syscall(115, size, (uintptr_t)list, 0, 0, 0, 0));
}

int nanosleep(const struct timespec *duration, struct timespec *remaining)
{
    return checked(enter_syscall(35, (uintptr_t)duration, (uintptr_t)remaining, 0, 0, 0, 0));
}

int usleep(useconds_t duration)
{
    struct timespec request = {duration / 1000000, (duration % 1000000) * 1000L};
    return nanosleep(&request, NULL);
}

int clock_gettime(clockid_t clock, struct timespec *result)
{
    return checked(enter_syscall(228, clock, (uintptr_t)result, 0, 0, 0, 0));
}
