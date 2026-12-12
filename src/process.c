// SPDX-License-Identifier: Apache-2.0
#include "guest.h"
#include "gui.h"
#include "clipboard.h"
#include "environment.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "blink/machine.h"

static void free_vector(char **vector)
{
    if (!vector)
        return;
    for (size_t i = 0; vector[i]; i++)
        free(vector[i]);
    free(vector);
}

static int copy_vector(struct guest *guest, uint64_t address, char ***result)
{
    enum { MAX_STRING = 65536, MAX_BYTES = 2 * 1024 * 1024 };
    char **vector = calloc(XJ_VECTOR_LIMIT + 1, sizeof(*vector));
    char *value = malloc(MAX_STRING);
    int error = (!vector || !value) ? -ENOMEM : 0;
    size_t bytes = 0;
    for (size_t i = 0; !error && address; i++) {
        uint64_t item;
        error = guest_read(guest, &item, address + i * sizeof(item), sizeof(item));
        if (error || !item)
            break;
        if (i == XJ_VECTOR_LIMIT) {
            error = -E2BIG;
            break;
        }
        error = guest_string(guest, item, value, MAX_STRING);
        if (!error && (bytes += strlen(value) + 1) > MAX_BYTES)
            error = -E2BIG;
        if (!error) {
            vector[i] = strdup(value);
            if (!vector[i])
                error = -ENOMEM;
        }
    }
    free(value);
    if (error)
        free_vector(vector);
    else
        *result = vector;
    return error;
}

static int64_t fork_guest(struct guest *guest)
{
    if (guest->vfork_pipe >= 0)
        return -EINVAL;
    if (thread_resources(guest) || audio_active(guest) || xnet_busy())
        return -ENOTSUP;
    size_t limit = sizeof(guest->children) / sizeof(guest->children[0]);
    size_t slot = 0;
    while (slot < limit && guest->children[slot])
        slot++;
    if (slot == limit)
        return -EAGAIN;
    int error = volume_disconnect(&guest->volume);
    if (error)
        return error;

    pid_t parent = getpid();
    pid_t child = fork();
    int saved = errno;
    if (!child) {
        gui_close(guest, 1);
        clipboard_close(guest, true);
        terminal_reset(guest);
        xnet_close(guest);
        memset(guest->children, 0, sizeof(guest->children));
        guest->parent_pid = parent;
        guest_signals_fork(guest);
        guest->task.pid = 0;
    } else if (child > 0) {
        guest->children[slot] = child;
    }
    error = volume_reconnect(&guest->volume, child == 0);
    if (error)
        guest_exit(guest, 126);
    if (!child)
        task_register(guest, NULL);
    return child < 0 ? -saved : child;
}

static int64_t vfork_guest(struct guest *guest)
{
    int notification[2];
    if (pipe2(notification, O_CLOEXEC) < 0)
        return -errno;
    int64_t child = fork_guest(guest);
    if (!child) {
        close(notification[0]);
        guest->vfork_pipe = notification[1];
        return 0;
    }
    close(notification[1]);
    if (child > 0) {
        char ignored;
        while (read(notification[0], &ignored, 1) < 0 && errno == EINTR)
            continue;
    }
    close(notification[0]);
    return child;
}

static int64_t exec_guest(struct guest *guest, const uint64_t args[6], bool inherit_env, bool native,
                          uint64_t cwd_address)
{
    if (guest->active_thread)
        return -ENOTSUP;
    char path[XJ_PATH], cwd[XJ_PATH];
    char **argv = NULL, **env = NULL;
    int error = guest_path(guest, AT_FDCWD, args[0], path);
    if (!error && cwd_address) {
        struct node node;
        error = guest_path(guest, AT_FDCWD, cwd_address, cwd);
        if (!error)
            error = volume_stat(&guest->volume, cwd, &node);
        if (!error && !S_ISDIR(node.mode))
            error = -ENOTDIR;
    }
    if (!error)
        error = copy_vector(guest, args[1], &argv);
    uint64_t env_address = inherit_env ? guest->env_vector : args[2];
    if (!error && (env_address || !native))
        error = copy_vector(guest, env_address, &env);
    if (!error && !argv[0]) {
        argv[0] = strdup(path);
        if (!argv[0])
            error = -ENOMEM;
    }

    if (!error)
        error = guest_stage_exec(guest, path, argv, env ? env : environment_values(guest),
                                 cwd_address ? cwd : NULL);
    free_vector(argv);
    free_vector(env);
    if (error)
        return error;
    return 0;
}

static int64_t spawn_guest(struct guest *guest, const uint64_t args[6], bool inherit_env)
{
    int terminal[2];
    int error = terminal_pair(guest, terminal);
    if (error)
        return error;
    // A private handshake reports exec errors before publishing the child PID.
    int handshake[2];
    if (pipe2(handshake, O_CLOEXEC) < 0) {
        error = -errno;
        if (terminal[0] >= 0) {
            close(terminal[0]);
            close(terminal[1]);
        }
        return error;
    }
    int64_t child = fork_guest(guest);
    if (terminal[0] >= 0)
        close(terminal[child == 0 ? 0 : 1]);
    if (child < 0) {
        close(handshake[0]);
        close(handshake[1]);
        if (terminal[0] >= 0)
            close(terminal[0]);
        return child;
    }
    if (!child) {
        close(handshake[0]);
        int64_t result = 0;
        if (terminal[1] >= 0) {
            result = files_redirect_stdio(guest, terminal[1]);
            close(terminal[1]);
            guest->terminal_child = !result;
        }
        if (!result)
            result = exec_guest(guest, args, inherit_env, true, inherit_env ? 0 : args[3]);
        if (!result) {
            close(handshake[1]);
            siglongjmp(guest->cpu->onhalt, 2);
        }
        ssize_t written;
        do {
            written = write(handshake[1], &result, sizeof(result));
        } while (written < 0 && errno == EINTR);
        close(handshake[1]);
        guest_exit(guest, 127);
    }

    close(handshake[1]);
    int64_t child_error;
    ssize_t count;
    do {
        count = read(handshake[0], &child_error, sizeof(child_error));
    } while (count < 0 && errno == EINTR);
    close(handshake[0]);
    if (!count) {
        if (terminal[0] >= 0)
            guest->terminal_master = terminal[0];
        return child;
    }
    if (terminal[0] >= 0)
        close(terminal[0]);
    if (count != sizeof(child_error))
        child_error = -EIO;
    int status;
    while (waitpid((pid_t)child, &status, 0) < 0 && errno == EINTR)
        continue;
    for (size_t i = 0; i < sizeof(guest->children) / sizeof(guest->children[0]); i++) {
        if (guest->children[i] == child)
            guest->children[i] = 0;
    }
    return child_error;
}

static pid_t *child_slot(struct guest *guest, pid_t pid)
{
    for (size_t i = 0; i < sizeof(guest->children) / sizeof(guest->children[0]); i++) {
        if (guest->children[i] == pid)
            return &guest->children[i];
    }
    return NULL;
}

static void forget_child(struct guest *guest, pid_t pid)
{
    pid_t *slot = child_slot(guest, pid);
    if (slot)
        *slot = 0;
}

static int64_t wait_guest(struct guest *guest, const uint64_t a[6])
{
    int options = (int)a[2];
    if (options & ~(WNOHANG | WUNTRACED | WCONTINUED))
        return -EINVAL;
    if ((a[1] && guest_check(guest, a[1], sizeof(int), PROT_WRITE)) ||
        (a[3] && guest_check(guest, a[3], sizeof(struct rusage), PROT_WRITE)))
        return -EFAULT;
    int status;
    struct rusage usage;
    pid_t pid = wait4((pid_t)a[0], &status, options, a[3] ? &usage : NULL);
    if (pid <= 0)
        return pid < 0 ? -errno : 0;
    if (WIFEXITED(status) || WIFSIGNALED(status))
        forget_child(guest, pid);
    if (a[1])
        guest_write(guest, a[1], &status, sizeof(status));
    if (a[3])
        guest_write(guest, a[3], &usage, sizeof(usage));
    return pid;
}

static int wait_child_event(struct guest *guest, const uint64_t a[6])
{
    int selector = (int)a[0], id = (int)a[1], options = (int)a[3];
    if ((selector != P_ALL && selector != P_PID && selector != P_PGID) ||
        (selector != P_ALL && id < 0) || (selector == P_PID && !id) ||
        !(options & (WEXITED | WSTOPPED | WCONTINUED)) ||
        (options & ~(WNOHANG | WEXITED | WSTOPPED | WCONTINUED | WNOWAIT)))
        return -EINVAL;
    if ((selector == P_PID && !child_slot(guest, id)) ||
        (selector == P_PGID && id && id != getpgrp()))
        return -ECHILD;

    siginfo_t info = {0};
    struct rusage usage = {0};
    if ((a[2] && guest_check(guest, a[2], sizeof(info), PROT_WRITE)) ||
        (a[4] && guest_check(guest, a[4], sizeof(usage), PROT_WRITE)))
        return -EFAULT;

    if (syscall(SYS_waitid, selector, id, &info, options, a[4] ? &usage : NULL) < 0)
        return -errno;
    if (!(options & WNOWAIT) && info.si_pid &&
        (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED))
        forget_child(guest, info.si_pid);

    info.si_uid = 0;
    int error = a[2] ? guest_write(guest, a[2], &info, sizeof(info)) : 0;
    if (!error && a[4] && info.si_pid)
        error = guest_write(guest, a[4], &usage, sizeof(usage));
    return error;
}

static int64_t priority_call(struct guest *guest, const uint64_t a[6], bool set)
{
    int which = (int)a[0], who = (int)a[1];
    if (which != PRIO_PROCESS)
        return which == PRIO_PGRP || which == PRIO_USER ? -ENOTSUP : -EINVAL;
    if (!who)
        who = getpid();
    if (who != getpid() && (who <= 0 || !child_slot(guest, who)))
        return -ESRCH;

    errno = 0;
    int nice_value = getpriority(PRIO_PROCESS, who);
    if (errno)
        return -errno;
    if (!set)
        return 20 - nice_value;
    int requested = (int)a[2];
    if (requested < nice_value)
        return -EACCES;
    return setpriority(PRIO_PROCESS, who, requested) < 0 ? -errno : 0;
}

int64_t process_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    switch (number) {
    case 57: case 7389:
        return fork_guest(guest);
    case 58:
        return vfork_guest(guest);
    case 59: case 7390: {
        int64_t error = exec_guest(guest, a, false, number == 7390, 0);
        if (error)
            return error;
        siglongjmp(guest->cpu->onhalt, 2);
    }
    case 61:
        return wait_guest(guest, a);
    case 247:
        return wait_child_event(guest, a);
    case 98: {
        struct rusage usage = {0};
        if (getrusage((int)a[0], &usage) < 0)
            return -errno;
        return guest_write(guest, a[1], &usage, sizeof(usage));
    }
    case 140: case 141:
        return priority_call(guest, a, number == 141);
    case 62: {
        if (!a[0] || a[0] > INT_MAX || a[1] >= XJ_SIGNAL_COUNT)
            return -EINVAL;
        pid_t pid = (pid_t)a[0];
        if (pid == getpid())
            return guest_signal_self(guest, a[1]);
        if (!child_slot(guest, pid))
            return -ESRCH;
        return kill(pid, (int)a[1]) < 0 ? -errno : 0;
    }
    case 7439:
        return spawn_guest(guest, (const uint64_t[6]){a[0]}, false);
    case 7451:
        return spawn_guest(guest, (const uint64_t[6]){a[0], a[1]}, false);
    case 7499: case 7520:
        return spawn_guest(guest, a, number == 7499);
    default:
        return XJ_UNHANDLED;
    }
}
