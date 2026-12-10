// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct task_record {
    uint64_t pid, parent, tid, cpu, level, threads, windows, memory, ticks;
    uint32_t process_state, thread_state;
    char process_name[32], thread_name[32];
};

struct system_stats {
    uint64_t total, busy, cpus, memory, free, timestamp;
};

struct task_list {
    struct guest *guest;
    uint64_t output;
    size_t used;
};

void task_register(struct guest *guest, const char *path)
{
    guest->task.pid = getpid();
    guest->task.parent = guest->parent_pid;
    guest->task.windows = 0;
    if (path) {
        const char *name = strrchr(path, '/');
        snprintf(guest->task.name, sizeof(guest->task.name), "%s", name ? name + 1 : path);
    }
    volume_task_set(&guest->volume, &guest->task);
}

void task_window(struct guest *guest, int change)
{
    if (change < 0 && !guest->task.windows)
        return;
    guest->task.windows += change;
    volume_task_set(&guest->volume, &guest->task);
}

static void task_measure(struct task_record *record)
{
    char path[64], line[4096];
    snprintf(path, sizeof(path), "/proc/%llu/stat", (unsigned long long)record->pid);
    FILE *stat = fopen(path, "re");
    if (!stat)
        return;
    bool read = fgets(line, sizeof(line), stat) != NULL;
    fclose(stat);
    char *cursor = read ? strrchr(line, ')') : NULL;
    if (!cursor)
        return;
    cursor++;
    char *save;
    for (unsigned field = 3; field <= 24; field++) {
        const char *value = strtok_r(field == 3 ? cursor : NULL, " \t\n", &save);
        if (!value)
            return;
        switch (field) {
        case 14: case 15:
            record->ticks += strtoull(value, NULL, 10);
            break;
        case 24: {
            long page = sysconf(_SC_PAGESIZE);
            long long rss = strtoll(value, NULL, 10);
            if (rss > 0 && page > 0)
                record->memory = (uint64_t)rss * page;
            break;
        }
        default:
            break;
        }
    }
}

static int copy_task(void *context, const struct volume_task *task)
{
    struct task_list *list = context;
    struct task_record record = {
        .pid = task->pid, .parent = task->parent, .tid = task->pid, .level = 2,
        .threads = 1, .windows = task->windows, .process_state = 1, .thread_state = 1,
    };
    memcpy(record.process_name, task->name, sizeof(record.process_name));
    memcpy(record.thread_name, task->name, sizeof(record.thread_name));
    task_measure(&record);
    if (task->pid == list->guest->task.pid) {
        for (size_t i = 0; i < XJ_THREAD_LIMIT; i++)
            record.threads += list->guest->threads[i] != NULL;
    }
    int error = guest_write(list->guest, list->output + list->used * sizeof(record), &record, sizeof(record));
    if (!error)
        list->used++;
    return error;
}

static int end_task(struct guest *guest, uint64_t pid)
{
    if (!pid || pid > INT_MAX)
        return -ESRCH;
    if ((pid_t)pid == getpid())
        return -EPERM;

#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    int fd = syscall(SYS_pidfd_open, (pid_t)pid, 0);
    if (fd >= 0) {
        int error = -ESRCH;
        if (volume_task_alive(&guest->volume, (pid_t)pid)) {
            int result = syscall(SYS_pidfd_send_signal, fd, SIGTERM, NULL, 0);
            error = result < 0 ? -errno : 0;
        }
        close(fd);
        return error;
    }
    if (errno != ENOSYS)
        return -errno;
#endif
    return process_call(guest, 62, (const uint64_t[6]){pid, SIGTERM});
}

static int report_stats(struct guest *guest, uint64_t output)
{
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    long page = sysconf(_SC_PAGESIZE);
    long memory = sysconf(_SC_PHYS_PAGES);
    long available = sysconf(_SC_AVPHYS_PAGES);
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct system_stats stats = {
        .cpus = cpus > 0 ? cpus : 1,
        .memory = memory > 0 && page > 0 ? (uint64_t)memory * page : 0,
        .free = available > 0 && page > 0 ? (uint64_t)available * page : 0,
        .timestamp = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec,
    };
    FILE *file = fopen("/proc/stat", "re");
    if (file) {
        unsigned long long user = 0, nice = 0, system = 0, idle = 0, wait = 0, irq = 0, soft = 0;
        if (fscanf(file, "cpu %llu %llu %llu %llu %llu %llu %llu", &user, &nice, &system,
                   &idle, &wait, &irq, &soft) >= 4) {
            stats.busy = user + nice + system + irq + soft;
            stats.total = stats.busy + idle + wait;
        }
        fclose(file);
    }
    return guest_write(guest, output, &stats, sizeof(stats));
}

int64_t task_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    if (number == 7449)
        return end_task(guest, a[0]);
    if (number == 7472)
        return report_stats(guest, a[0]);
    if (!a[0] || !a[1])
        return 0;
    struct task_list list = {.guest = guest, .output = a[0]};
    size_t capacity = a[1] < 1024 ? a[1] : 1024;
    return volume_tasks(&guest->volume, capacity, copy_task, &list);
}
