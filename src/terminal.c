// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

static void close_channel(struct guest *guest)
{
    if (guest->terminal_master >= 0)
        close(guest->terminal_master);
    guest->terminal_master = -1;
    guest->terminal_input_size = 0;
}

void terminal_reset(struct guest *guest)
{
    close_channel(guest);
    guest->terminal_owner = false;
}

int terminal_pair(struct guest *guest, int pair[2])
{
    pair[0] = pair[1] = -1;
    if (!guest->terminal_owner)
        return 0;
    if (guest->terminal_master >= 0) {
        struct pollfd old = {.fd = guest->terminal_master, .events = POLLIN};
        if (poll(&old, 1, 0) <= 0 || !(old.revents & POLLHUP) || (old.revents & POLLIN))
            return -EBUSY;
        close_channel(guest);
    }
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (master < 0)
        return -errno;
    char path[128];
    int error = grantpt(master) < 0 || unlockpt(master) < 0 ? -errno : -ptsname_r(master, path, sizeof(path));
    int slave = error ? -1 : open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (slave < 0 && !error)
        error = -errno;
    if (!error) {
        struct termios mode;
        const struct winsize size = {.ws_row = 25, .ws_col = 80};
        if (tcgetattr(slave, &mode) < 0) {
            error = -errno;
        } else {
            mode.c_lflag &= ~(ECHO | ECHONL);
            if (tcsetattr(slave, TCSANOW, &mode) < 0 || ioctl(slave, TIOCSWINSZ, &size) < 0)
                error = -errno;
        }
    }
    if (error) {
        if (slave >= 0)
            close(slave);
        close(master);
        return error;
    }
    pair[0] = master;
    pair[1] = slave;
    return 0;
}

static int read_output(struct guest *guest, uint64_t address)
{
    int error = guest_check(guest, address, XJ_TERMINAL_BYTES, PROT_WRITE);
    if (error)
        return error;
    char text[XJ_TERMINAL_BYTES];
    ssize_t count = 0;
    if (guest->terminal_master >= 0) {
        do {
            count = read(guest->terminal_master, text, sizeof(text) - 1);
        } while (count < 0 && errno == EINTR);
        if (count == 0 || (count < 0 && errno == EIO))
            close_channel(guest);
        else if (count < 0 && errno != EAGAIN)
            return -errno;
    }
    if (count < 0)
        count = 0;
    text[count] = 0;
    return guest_write(guest, address, text, count + 1);
}

static int flush_input(struct guest *guest)
{
    while (guest->terminal_input_size) {
        ssize_t count = write(guest->terminal_master, guest->terminal_input, guest->terminal_input_size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            return errno == EAGAIN ? 0 : -errno;
        if (!count)
            return -EIO;
        guest->terminal_input_size -= count;
        memmove(guest->terminal_input, guest->terminal_input + count, guest->terminal_input_size);
    }
    return 0;
}

int64_t terminal_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    switch (number) {
    case 3801:
        return guest->terminal_child;
    case UINT64_C(128956723895689204):
        guest->terminal_owner = true;
        return 0;
    case UINT64_C(128956723895689205): {
        if (guest->terminal_master < 0)
            return -ENOTCONN;
        int error = flush_input(guest);
        if (error || guest->terminal_input_size)
            return error ? error : -EAGAIN;
        error = guest_string(guest, a[0], guest->terminal_input, sizeof(guest->terminal_input));
        if (error)
            return error;
        guest->terminal_input_size = strlen(guest->terminal_input);
        return flush_input(guest);
    }
    case UINT64_C(128956723895689206):
        return read_output(guest, a[0]);
    case UINT64_C(128956723895689207): {
        if (guest->terminal_master < 0 || flush_input(guest))
            return 0;
        struct pollfd channel = {.fd = guest->terminal_master, .events = POLLOUT};
        if (poll(&channel, 1, 0) <= 0 || channel.revents & (POLLERR | POLLHUP | POLLNVAL))
            return 0;
        struct termios flags;
        const int waiting = 1;
        const int no_echo = 2;
        return tcgetattr(channel.fd, &flags) == 0 && !(flags.c_lflag & ICANON) && !(flags.c_lflag & ECHO)
            ? waiting | no_echo : waiting;
    }
    case UINT64_C(128956723895689208):
        return 0; // Reading the PTY already dequeues the bytes.
    default:
        return XJ_UNHANDLED;
    }
}
