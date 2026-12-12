// SPDX-License-Identifier: Apache-2.0
#include <stdint.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <time.h>

static long call(long number, long first, long second, long third, long fourth, long fifth, long sixth)
{
    register long r10 __asm__("r10") = fourth;
    register long r8 __asm__("r8") = fifth;
    register long r9 __asm__("r9") = sixth;
    __asm__ volatile("syscall" : "+a"(number)
                     : "D"(first), "S"(second), "d"(third), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
}

#define PTR(value) ((long)(uintptr_t)(value))

static int bound_socket(int type, struct sockaddr_in *address)
{
    int fd = call(41, AF_INET, type, 0, 0, 0, 0);
    if (fd < 0)
        return fd;
    uint32_t length = sizeof(*address);
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = 0x0100007f};
    if (call(49, fd, PTR(address), length, 0, 0, 0) ||
        call(51, fd, PTR(address), PTR(&length), 0, 0, 0) || !address->sin_port)
        return -1;
    return fd;
}

static int check_udp(void)
{
    struct sockaddr_in peer, from = {0};
    int server = bound_socket(SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, &peer);
    int client = call(41, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);
    char received;
    if (server < 0 || client < 0 || call(72, server, 1, 0, 0, 0, 0) != 1 ||
        call(45, server, PTR(&received), 1, 8, 0, 0) != -11)
        return 1;
    if (call(44, client, PTR("U"), 1, 0, PTR(&peer), sizeof(peer)) != 1 ||
        call(45, server, PTR(&received), 1, 1, 0, 0) != 1 || received != 'U')
        return 2;
    uint32_t length = sizeof(from);
    received = 0;
    if (call(45, server, PTR(&received), 1, 0, PTR(&from), PTR(&length)) != 1 ||
        received != 'U' || from.sin_family != AF_INET || !from.sin_port)
        return 3;
    return 0;
}

static int check_tcp(void)
{
    struct sockaddr_in peer;
    int server = bound_socket(SOCK_STREAM, &peer);
    int client = call(41, AF_INET, SOCK_STREAM, 0, 0, 0, 0);
    if (server < 0 || client < 0 || call(50, server, 2, 0, 0, 0, 0) ||
        call(42, client, PTR(&peer), sizeof(peer), 0, 0, 0))
        return 4;
    int received_fd = call(288, server, 0, 0, SOCK_CLOEXEC, 0, 0);
    uint32_t size = 4, option = 0;
    if (received_fd < 0 || call(55, received_fd, 1, 3, PTR(&option), PTR(&size), 0) ||
        option != SOCK_STREAM || size != 4)
        return 5;
    char received;
    if (call(1, client, PTR("T"), 1, 0, 0, 0) != 1 ||
        call(0, received_fd, PTR(&received), 1, 0, 0, 0) != 1 || received != 'T')
        return 6;
    return 0;
}

static int check_dns(int fd)
{
    if (fd < 0 || call(1, fd, PTR("ipv4 127.0.0.1"), 14, 0, 0, 0) != 14)
        return 7;
    char reply[80] = {0};
    static const char expected[] = "127.0.0.1";
    if (call(0, fd, PTR(reply), sizeof(reply), 0, 0, 0) != sizeof(expected) - 1)
        return 8;
    for (unsigned i = 0; i < sizeof(expected); i++)
        if (reply[i] != expected[i])
            return 9;
    return 0;
}

static int check_select(void)
{
    int pipe[2];
    if (call(22, PTR(pipe), 0, 0, 0, 0, 0))
        return 11;
    fd_set readable = {0}, writable = {0};
    struct timeval timeout = {0};
    FD_SET(pipe[0], &readable);
    FD_SET(pipe[1], &writable);
    if (call(23, pipe[1] + 1, PTR(&readable), PTR(&writable), 0, PTR(&timeout), 0) != 1 ||
        FD_ISSET(pipe[0], &readable) || !FD_ISSET(pipe[1], &writable))
        return 12;
    if (call(1, pipe[1], PTR("P"), 1, 0, 0, 0) != 1)
        return 13;
    FD_SET(pipe[0], &readable);
    if (call(23, pipe[1] + 1, PTR(&readable), PTR(&writable), 0, PTR(&timeout), 0) != 2 ||
        !FD_ISSET(pipe[0], &readable) || !FD_ISSET(pipe[1], &writable))
        return 14;
    if (call(3, pipe[1], 0, 0, 0, 0, 0) ||
        call(23, pipe[1] + 1, 0, PTR(&writable), 0, PTR(&timeout), 0) != -EBADF)
        return 15;
    char byte;
    if (call(0, pipe[0], PTR(&byte), 1, 0, 0, 0) != 1 || byte != 'P' ||
        call(23, pipe[0] + 1, PTR(&readable), 0, 0, PTR(&timeout), 0) != 1)
        return 16;
    return 0;
}

static volatile int delivered;

static void handle_signal(int signum)
{
    delivered = signum;
}

__attribute__((naked)) static void restore_signal(void)
{
    __asm__("mov $15, %eax; syscall; ud2");
}

static int check_ppoll(void)
{
    int pipe[2];
    if (call(22, PTR(pipe), 0, 0, 0, 0, 0))
        return 17;
    struct pollfd fds[] = {{.fd = pipe[0], .events = POLLIN},
                           {.fd = pipe[1], .events = POLLOUT}};
    struct timespec left = {1, 0};
    if (call(271, PTR(fds), 2, PTR(&left), 0, 0, 0) != 1 ||
        fds[0].revents || fds[1].revents != POLLOUT || left.tv_sec)
        return 18;
    left = (struct timespec){.tv_nsec = 2000000};
    if (call(271, PTR(fds), 1, PTR(&left), 0, 0, 0) || left.tv_sec || left.tv_nsec)
        return 19;
    const uint64_t blocked = UINT64_C(1) << SIGUSR1, unblocked = 0;
    const uint64_t action[] = {PTR(handle_signal), 0, PTR(restore_signal), 0};
    long pid = call(39, 0, 0, 0, 0, 0, 0);
    if (call(13, SIGUSR1, PTR(action), 0, 8, 0, 0) ||
        call(14, 0, PTR(&blocked), 0, 8, 0, 0) ||
        call(62, pid, SIGUSR1, 0, 0, 0, 0) || delivered)
        return 20;
    left = (struct timespec){1, 0};
    if (call(271, 0, 0, PTR(&left), PTR(&unblocked), 8, 0) != -EINTR ||
        delivered != SIGUSR1 || (!left.tv_sec && !left.tv_nsec))
        return 21;
    uint64_t current = 0;
    if (call(14, 0, 0, PTR(&current), 8, 0, 0) || current != blocked ||
        call(271, 0, 0, PTR(&left), PTR(&unblocked), 4, 0) != -EINVAL)
        return 22;
    return 0;
}

void _start(int argc, char **argv)
{
    const char *path = "/run/dns/resolve";
    int fd = call(2, PTR(path), 0, 0, 0, 0, 0);
    int status;
    if (argc == 2 && argv[1][0] == 'o') {
        status = fd != -100 || call(41, AF_INET, SOCK_STREAM, 0, 0, 0, 0) != -100 ? 10 : 0;
    } else {
        status = check_udp();
        if (!status)
            status = check_tcp();
        if (!status)
            status = check_dns(fd);
        if (!status)
            status = check_select();
        if (!status)
            status = check_ppoll();
    }
    call(60, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
