// SPDX-License-Identifier: Apache-2.0
#include "guest.h"
#include "gui.h"
#include "environment.h"

#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "blink/machine.h"

static bool clock_id(uint64_t id)
{
    return id == CLOCK_REALTIME || id == CLOCK_MONOTONIC || id == CLOCK_PROCESS_CPUTIME_ID ||
        id == CLOCK_THREAD_CPUTIME_ID || id == CLOCK_MONOTONIC_RAW ||
        id == CLOCK_REALTIME_COARSE || id == CLOCK_MONOTONIC_COARSE || id == CLOCK_BOOTTIME;
}

static int write_time(struct guest *guest, uint64_t out, uint64_t clock, bool resolution)
{
    struct timespec value;
    if (!clock_id(clock))
        return -EINVAL;
    int result = resolution ? clock_getres((clockid_t)clock, &value) : clock_gettime((clockid_t)clock, &value);
    if (result < 0)
        return -errno;
    const int64_t fields[] = {value.tv_sec, value.tv_nsec};
    return !out && resolution ? 0 : guest_write(guest, out, fields, sizeof(fields));
}

static uint64_t ticks(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) < 0)
        return 0;
    return (uint64_t)value.tv_sec * 1000000000 + (uint64_t)value.tv_nsec;
}

static int sleep_time(struct guest *guest, uint64_t source, uint64_t out, uint64_t clock, int flags)
{
    if (!clock_id(clock) || (flags != 0 && flags != TIMER_ABSTIME))
        return -EINVAL;
    int64_t fields[2];
    int error = guest_read(guest, fields, source, sizeof(fields));
    if (error)
        return error;
    if (fields[0] < 0 || fields[1] < 0 || fields[1] >= 1000000000)
        return -EINVAL;
    struct timespec value = {.tv_sec = fields[0], .tv_nsec = fields[1]}, left;
    int result = clock_nanosleep((clockid_t)clock, flags, &value, &left);
    if (result == EINTR && out && !flags) {
        const int64_t remaining[] = {left.tv_sec, left.tv_nsec};
        error = guest_write(guest, out, remaining, sizeof(remaining));
    }
    return error ? error : -result;
}

static int64_t console_input(struct guest *guest, uint64_t out, uint64_t size, bool line)
{
    int fd = fd_host(guest, 0);
    if (fd < 0)
        return fd;
    if (!size || size > 8192)
        return -EINVAL;
    char text[8192];
    size_t count = 0;
    while (count + 1 < size) {
        char byte;
        ssize_t result = read(fd, &byte, 1);
        if (result < 0)
            return -errno;
        if (!result || byte == '\n' || byte == '\r' ||
            (!line && (byte == ' ' || byte == '\t')))
            break;
        text[count++] = byte;
    }
    text[count] = 0;
    int error = guest_write(guest, out, text, count + 1);
    return error ? error : (int64_t)count;
}

static int64_t console_output(struct guest *guest, uint64_t address, bool line)
{
    char text[8192];
    int error = guest_string(guest, address, text, sizeof(text));
    if (error)
        return error;
    int fd = fd_host(guest, 1);
    if (fd < 0)
        return fd;
    size_t length = strlen(text);
    if (line) {
        if (length == sizeof(text) - 1)
            return -ENAMETOOLONG;
        text[length++] = '\n';
    }
    for (size_t offset = 0; offset < length;) {
        ssize_t written = write(fd, text + offset, length - offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return written ? -errno : -EIO;
        offset += (size_t)written;
    }
    return 0;
}

static int64_t random_bytes(struct guest *guest, uint64_t dest, uint64_t count, uint64_t flags)
{
    char buffer[8192];
    if (flags & ~(GRND_NONBLOCK | GRND_RANDOM))
        return -EINVAL;
    if (count > sizeof(buffer))
        count = sizeof(buffer);
    ssize_t result = getrandom(buffer, count, (unsigned)flags);
    if (result < 0)
        return -errno;
    int error = guest_write(guest, dest, buffer, (size_t)result);
    return error ? error : result;
}

int64_t system_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    switch (number) {
    case 24:
        return sched_yield() < 0 ? -errno : 0;
    case 35:
        return sleep_time(guest, a[0], a[1], CLOCK_MONOTONIC, 0);
    case 39:
        return getpid();
    case 186: case 218:
        return guest->active_thread ? guest->cpu->tid : getpid();
    case 63: {
        const char names[6][65] = {"XJ380", "xj380layer", "XSK2.1", "XJ380Layer", "x86_64", ""};
        return guest_write(guest, a[0], names, sizeof(names));
    }
    case 102: case 104: case 107: case 108:
        // These identifiers belong to the guest ABI.
        return 0;
    case 110:
        return guest->parent_pid;
    case 115: {
        const uint32_t group = 0;
        int capacity = (int)a[0];
        if (capacity < 0)
            return -EINVAL;
        int error = capacity ? guest_write(guest, a[1], &group, sizeof(group)) : 0;
        return error ? error : 1;
    }
    case 201: {
        int64_t now = time(NULL);
        if (a[0]) {
            int error = guest_write(guest, a[0], &now, sizeof(now));
            if (error)
                return error;
        }
        return now;
    }
    case 228: case 229:
        return write_time(guest, a[1], a[0], number == 229);
    case 230:
        return sleep_time(guest, a[2], a[3], a[0], (int)a[1]);
    case 318:
        return random_bytes(guest, a[0], a[1], a[2]);
    case 7381: case 7385: case 7386: case 7427:
        return console_output(guest, a[0], number == 7385);
    case 7382:
        return console_input(guest, a[0], a[1] ? a[1] : 1024, a[2] != 0);
    case 7383: {
        int fd = fd_host(guest, 0);
        if (fd < 0)
            return fd;
        unsigned char byte;
        ssize_t count = read(fd, &byte, 1);
        return count > 0 ? byte : count < 0 ? -errno : -1;
    }
    case 7384: {
        int fd = fd_host(guest, 1);
        return fd < 0 ? fd : write(fd, "\n", 1) < 0 ? -errno : 0;
    }
    case 7391: {
        static const char version[] = "XINGJI XJ380 Singularity 1.0.0";
        return guest_write(guest, a[0], version, sizeof(version));
    }
    case 7412:
        return time(NULL);
    case 7413: case 7453: {
        const struct { char name[64]; uint32_t type; } user = {"guest", 2};
        if (number == 7453 && !a[1])
            return 0;
        int error = guest_write(guest, a[0], &user, sizeof(user));
        return error ? error : (number == 7453 ? 1 : 0);
    }
    case 7418:
        return console_input(guest, a[0], 1024, true);
    case 7430: {
        uint64_t start = ticks();
        uint64_t duration = a[0] > (UINT64_MAX - start) / 1000000 ?
            UINT64_MAX - start : a[0] * 1000000;
        uint64_t deadline = start + duration;
        do {
            bool pump = guest->gui && !guest->call_depth && !guest->active_thread;
            if (pump)
                gui_poll(guest);
            uint64_t now = ticks();
            if (now >= deadline)
                break;
            uint64_t left = deadline - now;
            if (pump && left > 16000000)
                left = 16000000;
            struct timespec wait = {.tv_sec = left / 1000000000, .tv_nsec = left % 1000000000};
            if (nanosleep(&wait, NULL) < 0)
                return -errno;
        } while (guest->gui);
        return 0;
    }
    case 7433: {
        time_t now = time(NULL);
        struct tm value;
        if (!localtime_r(&now, &value))
            return -EIO;
        const int32_t result[] = {value.tm_sec, value.tm_min, value.tm_hour, value.tm_mday,
            value.tm_mon + 1, value.tm_year + 1900, value.tm_wday + 1, value.tm_yday, value.tm_isdst};
        return guest_write(guest, a[0], result, sizeof(result));
    }
    case 7434: {
        static const char model[] = "x86-64";
        return guest_write(guest, a[0], model, sizeof(model));
    }
    case 7435:
        return 1024 * 1024;
    case 7452:
        return 0;
    case 7459:
        return (int64_t)ticks();
    case 7497: {
        const uint8_t permissions[] = {1, 1, 1, 1, 1, 1, 1};
        return guest_write(guest, a[0], permissions, sizeof(permissions));
    }
    case 7496: case 7498:
        return -EPERM;
    case 7500: case 7501: {
        char path[XJ_PATH];
        return guest_path(guest, -100, a[0], path);
    }
    case 7502:
        // Album read, write and delete belong to the volume's sole guest account.
        return a[0] >= 1 && a[0] <= 3 ? 0 : -EINVAL;
    case 7521:
        return environment_call(guest, a);
    case UINT64_C(128956723895689214):
        return guest->ui_language;
    default:
        return XJ_UNHANDLED;
    }
}
