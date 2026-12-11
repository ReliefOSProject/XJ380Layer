// SPDX-License-Identifier: Apache-2.0
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

extern int64_t xapi_RequestSpecialPermission(uint64_t permission);
extern int64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static int check_mount(void)
{
    char path[1024];
    struct {
        uint64_t total, free, available;
        uint32_t flags, reserved;
        char name[256], filesystem[32];
    } info;
    if (enter_syscall(7509, (uintptr_t)path, 1, 0, 0, 0, 0) != 1 || strcmp(path, "/") ||
        enter_syscall(7509, (uintptr_t)path, 0, 0, 0, 0, 0) != -EINVAL ||
        enter_syscall(7509, (uintptr_t)path, 257, 0, 0, 0, 0) != -EINVAL ||
        enter_syscall(7509, 0, 1, 0, 0, 0, 0) != -EFAULT)
        return 17;
    if (enter_syscall(7505, (uintptr_t)path, (uintptr_t)&info, 0, 0, 0, 0) ||
        strcmp(info.name, "/") || strcmp(info.filesystem, "sqlite") || info.flags ||
        info.total || info.free || info.available ||
        enter_syscall(7505, (uintptr_t)"/user", (uintptr_t)&info, 0, 0, 0, 0) != -ENODEV ||
        enter_syscall(7505, (uintptr_t)"/nonexistent", (uintptr_t)&info, 0, 0, 0, 0) != -ENOENT ||
        enter_syscall(7505, (uintptr_t)path, 0, 0, 0, 0, 0) != -EFAULT)
        return 18;
    return 0;
}

static int check_directory(void)
{
    DIR *dir = opendir(".");
    if (!dir)
        return 1;
    const char *names[] = {".", "..", "sample"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const struct dirent *entry = readdir(dir);
        if (!entry || strcmp(entry->d_name, names[i]) ||
            entry->d_type != (i == 2 ? DT_REG : DT_DIR) || entry->d_off != (long)(i + 1))
            return 2;
    }
    errno = 0;
    if (readdir(dir) || errno || closedir(dir))
        return 3;
    return opendir("sample") || errno != ENOTDIR ? 4 : 0;
}

static int check_umask(void)
{
    if (enter_syscall(95, 0022, 0, 0, 0, 0, 0) != 0022 ||
        enter_syscall(95, 0027, 0, 0, 0, 0, 0) != 0022)
        return 1;
    int file = open("/user/umask-file", O_CREAT | O_EXCL | O_WRONLY, 0666);
    struct stat info;
    if (file < 0 || fstat(file, &info) || (info.st_mode & 0777) != 0640 || close(file))
        return 2;
    if (mkdir("/user/umask-directory", 0777) || stat("/user/umask-directory", &info) ||
        (info.st_mode & 0777) != 0750)
        return 3;
    if (enter_syscall(95, 0022, 0, 0, 0, 0, 0) != 0027 ||
        unlink("/user/umask-file") || rmdir("/user/umask-directory"))
        return 4;
    return 0;
}

static int test_files(void)
{
    if (check_umask())
        return 20;
    int directory = open("/user", O_RDONLY | O_DIRECTORY);
    if (directory < 0 || mkdirat(directory, "shared-runtime", 0700))
        return 1;
    int subdirectory = openat(directory, "shared-runtime", O_RDONLY | O_DIRECTORY);
    if (subdirectory < 0 || fchdir(subdirectory))
        return 2;
    char cwd[64];
    if (getcwd(cwd, sizeof(cwd)) != cwd || strcmp(cwd, "/user/shared-runtime"))
        return 3;
    if (getcwd(cwd, 2) || errno != ERANGE)
        return 4;

    int file = openat(subdirectory, "sample", O_CREAT | O_EXCL | O_RDWR, 0640);
    if (file < 0)
        return 5;
    if (check_directory())
        return 16;
    int copy = dup(file);
    char first[] = "ab", second[] = "cd";
    struct iovec vectors[] = {{first, 2}, {second, 2}};
    if (copy < 0 || writev(copy, vectors, 2) != 4 || fdatasync(copy) ||
        lseek(file, 0, SEEK_CUR) != 4 || lseek(file, 0, SEEK_SET))
        return 6;
    first[0] = second[0] = 0;
    if (readv(file, vectors, 2) != 4 || strcmp(first, "ab") || strcmp(second, "cd"))
        return 7;

    struct stat info;
    if (fstatat(subdirectory, "sample", &info, AT_SYMLINK_NOFOLLOW) ||
        !S_ISREG(info.st_mode) || (info.st_mode & 0777) != 0640 || info.st_size != 4)
        return 8;
    if (fchmod(file, 0600) || chmod("sample", 0644) ||
        lstat("sample", &info) || (info.st_mode & 0777) != 0644 || access("sample", R_OK))
        return 9;
    if (fchdir(file) != -1 || errno != ENOTDIR)
        return 10;

    int replacement = creat("empty", 0600);
    if (replacement < 0 || dup2(file, replacement) != replacement ||
        lseek(replacement, 0, SEEK_CUR) != 4)
        return 11;
    if (rename("empty", "renamed") || renameat(subdirectory, "sample", directory, "moved"))
        return 12;
    if (openat(subdirectory, "sample", O_RDONLY) != -1 || errno != ENOENT)
        return 13;
    if (close(replacement) || close(copy) || close(file) || unlink("renamed") ||
        chdir("/user") || rmdir("shared-runtime") || close(subdirectory) ||
        unlink("moved") || close(directory))
        return 14;
    if (xapi_RequestSpecialPermission(0) != -EINVAL ||
        xapi_RequestSpecialPermission(1) || xapi_RequestSpecialPermission(2) ||
        xapi_RequestSpecialPermission(3) || xapi_RequestSpecialPermission(4) != -EINVAL ||
        stat("/users/guest/picture", &info) || !S_ISDIR(info.st_mode))
        return 15;
    return 0;
}

__attribute__((force_align_arg_pointer))
void _start(void)
{
    int result = test_files();
    _exit(result ? result : check_mount());
}
