// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

int resolve_name(char *query, char *reply, size_t capacity)
{
    while (isspace((unsigned char)*query))
        query++;
    size_t length = strlen(query);
    while (length && isspace((unsigned char)query[length - 1]))
        query[--length] = 0;

    int family = AF_INET;
    if (!strncmp(query, "ipv4 ", 5))
        query += 5;
    else if (!strncmp(query, "ipv6 ", 5)) {
        family = AF_INET6;
        query += 5;
    } else if (!strncmp(query, "ptr ", 4)) {
        struct sockaddr_in ip4 = {.sin_family = AF_INET};
        struct sockaddr_in6 ip6 = {.sin6_family = AF_INET6};
        query += 4;
        int result;
        if (inet_pton(AF_INET, query, &ip4.sin_addr) == 1)
            result = getnameinfo((struct sockaddr *)&ip4, sizeof(ip4),
                                 reply, capacity, NULL, 0, NI_NAMEREQD);
        else if (inet_pton(AF_INET6, query, &ip6.sin6_addr) == 1)
            result = getnameinfo((struct sockaddr *)&ip6, sizeof(ip6),
                                 reply, capacity, NULL, 0, NI_NAMEREQD);
        else
            return -EINVAL;
        return result ? 0 : (int)strlen(reply);
    }

    if (!*query || strpbrk(query, " \t\r\n"))
        return -EINVAL;
    struct addrinfo hints = {.ai_family = family, .ai_socktype = SOCK_STREAM}, *entries;
    if (getaddrinfo(query, NULL, &hints, &entries))
        return 0;
    const void *address = family == AF_INET
        ? (const void *)&((struct sockaddr_in *)entries->ai_addr)->sin_addr
        : (const void *)&((struct sockaddr_in6 *)entries->ai_addr)->sin6_addr;
    const char *result = inet_ntop(family, address, reply, capacity);
    freeaddrinfo(entries);
    return result ? (int)strlen(reply) : -ENOSPC;
}

static int new_socket(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    const int domain = (int)a[0], type = (int)a[1], protocol = (int)a[2];
    const int base = type & 15;
    if (base != SOCK_STREAM && base != SOCK_DGRAM)
        return -ESOCKTNOSUPPORT;
    if (type & ~(15 | SOCK_NONBLOCK | SOCK_CLOEXEC))
        return -EINVAL;
    int flags = type & SOCK_NONBLOCK ? O_NONBLOCK : 0;
    if (type & SOCK_CLOEXEC)
        flags |= O_CLOEXEC;

    if (number == 53) {
        if (domain != AF_UNIX)
            return -EAFNOSUPPORT;
        int error = guest_check(guest, a[3], 2 * sizeof(int32_t), PROT_WRITE);
        if (error)
            return error;
        int pair[2];
        if (socketpair(domain, type | SOCK_CLOEXEC, protocol, pair) < 0)
            return -errno;
        int32_t fds[] = {fd_socket_add(guest, pair[0], flags), fd_socket_add(guest, pair[1], flags)};
        error = fds[0] < 0 ? fds[0] : fds[1] < 0 ? fds[1] : guest_write(guest, a[3], fds, sizeof(fds));
        if (error) {
            fd_close(guest, fds[0]);
            fd_close(guest, fds[1]);
        }
        return error;
    }

    if (domain != AF_INET && domain != AF_INET6)
        return -EAFNOSUPPORT;
    if (guest->options->offline)
        return -ENETDOWN;
    if ((base == SOCK_STREAM && protocol && protocol != IPPROTO_TCP) ||
        (base == SOCK_DGRAM && protocol && protocol != IPPROTO_UDP))
        return -EPROTONOSUPPORT;
    int host = socket(domain, type | SOCK_CLOEXEC, protocol);
    return host < 0 ? -errno : fd_socket_add(guest, host, flags);
}

static int read_address(struct guest *guest, uint64_t address, uint64_t size,
                        struct sockaddr_storage *value)
{
    if (size < sizeof(sa_family_t) || size > sizeof(*value))
        return -EINVAL;
    int error = guest_read(guest, value, address, size);
    if (error)
        return error;
    switch (value->ss_family) {
    case AF_UNSPEC:
        return 0;
    case AF_INET:
        return size < sizeof(struct sockaddr_in) ? -EINVAL : 0;
    case AF_INET6:
        return size < sizeof(struct sockaddr_in6) ? -EINVAL : 0;
    default:
        return -EAFNOSUPPORT;
    }
}

static int output_capacity(struct guest *guest, uint64_t buffer, uint64_t length,
                           size_t maximum, socklen_t *capacity)
{
    int error = guest_read(guest, capacity, length, sizeof(*capacity));
    if (!error)
        error = guest_check(guest, length, sizeof(*capacity), PROT_WRITE);
    if (error)
        return error;
    if (*capacity > maximum)
        *capacity = maximum;
    return guest_check(guest, buffer, *capacity, PROT_WRITE);
}

static int copy_output(struct guest *guest, uint64_t buffer, uint64_t length,
                       const void *data, socklen_t actual, socklen_t capacity)
{
    int error = guest_write(guest, buffer, data, actual < capacity ? actual : capacity);
    return error ? error : guest_write(guest, length, &actual, sizeof(actual));
}

static int socket_name(struct guest *guest, int fd, uint64_t number, const uint64_t a[6])
{
    struct sockaddr_storage value = {0};
    struct sockaddr *address = (struct sockaddr *)&value;
    socklen_t size = sizeof(value), capacity = 0;
    bool accepting = number == 43 || number == 288;
    if (!accepting || a[1]) {
        int error = output_capacity(guest, a[1], a[2], sizeof(value), &capacity);
        if (error)
            return error;
    }
    if (!accepting) {
        int result = number == 51 ? getsockname(fd, address, &size) : getpeername(fd, address, &size);
        return result < 0 ? -errno : copy_output(guest, a[1], a[2], &value, size, capacity);
    }
    int flags = number == 288 ? (int)a[3] : 0;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
        return -EINVAL;
    int connection = accept4(fd, a[1] ? address : NULL, a[1] ? &size : NULL, flags | SOCK_CLOEXEC);
    if (connection < 0)
        return -errno;
    int newfd = fd_socket_add(guest, connection, flags);
    if (newfd >= 0 && a[1]) {
        int error = copy_output(guest, a[1], a[2], &value, size, capacity);
        if (error) {
            fd_close(guest, newfd);
            return error;
        }
    }
    return newfd;
}

static int message_flags(uint64_t guest_flags)
{
    if (guest_flags & ~UINT64_C(63))
        return -EINVAL;
    const int host_flags[] = {MSG_PEEK, MSG_WAITALL, MSG_OOB, MSG_DONTWAIT, MSG_MORE, MSG_NOSIGNAL};
    int result = 0;
    for (size_t i = 0; i < sizeof(host_flags) / sizeof(host_flags[0]); i++)
        if (guest_flags & (UINT64_C(1) << i))
            result |= host_flags[i];
    return result;
}

static int64_t socket_io(struct guest *guest, int fd, const uint64_t a[6], bool sending)
{
    enum { BUFFER_LIMIT = 1024 * 1024 };
    int flags = message_flags(a[3]);
    if (flags < 0)
        return flags;
    struct sockaddr_storage value = {0};
    struct sockaddr *address = a[4] ? (struct sockaddr *)&value : NULL;
    socklen_t size = sizeof(value), capacity = 0;
    int error = 0;
    if (address) {
        error = sending ? read_address(guest, a[4], a[5], &value)
                        : output_capacity(guest, a[4], a[5], sizeof(value), &capacity);
        if (error)
            return error;
    }
    size_t length = a[2] > BUFFER_LIMIT ? BUFFER_LIMIT : a[2];
    void *data = malloc(length ? length : 1);
    if (!data)
        return -ENOMEM;
    error = sending ? guest_read(guest, data, a[1], length) : guest_check(guest, a[1], length, PROT_WRITE);
    int64_t result = error;
    if (!error && sending) {
        result = sendto(fd, data, length, flags | MSG_NOSIGNAL, address, address ? a[5] : 0);
        if (result < 0)
            result = -errno;
    } else if (!error) {
        result = recvfrom(fd, data, length, flags, address, address ? &size : NULL);
        if (result < 0)
            result = -errno;
        else {
            error = guest_write(guest, a[1], data, (size_t)result);
            if (!error && address)
                error = copy_output(guest, a[4], a[5], &value, size, capacity);
            if (error)
                result = error;
        }
    }
    free(data);
    return result;
}

static int socket_option(struct guest *guest, int fd, const uint64_t a[6], bool setting)
{
    int level = (int)a[1], option = (int)a[2], host_option = -1;
    if (level == SOL_SOCKET) {
        switch (option) {
        case 1: case 2: case 3: case 4: case 6: case 7: case 8: case 9:
        case 13: case 18: case 19: case 30:
            host_option = option;
            break;
        case 66:
            host_option = SO_SNDTIMEO;
            break;
        case 67:
            host_option = SO_RCVTIMEO;
            break;
        }
    } else if (level == IPPROTO_TCP && (option == 1 || (option >= 3 && option <= 5))) {
        host_option = option;
    } else if (level == IPPROTO_IPV6 && option == IPV6_V6ONLY) {
        host_option = option;
    }
    if (host_option < 0)
        return -ENOPROTOOPT;

    unsigned char value[32] = {0};
    if (setting) {
        if (a[4] > sizeof(value))
            return -EINVAL;
        int error = guest_read(guest, value, a[3], a[4]);
        return error ? error : setsockopt(fd, level, host_option, value, a[4]) < 0 ? -errno : 0;
    }
    socklen_t size = sizeof(value), capacity;
    int error = output_capacity(guest, a[3], a[4], sizeof(value), &capacity);
    if (error)
        return error;
    if (getsockopt(fd, level, host_option, value, &size) < 0)
        return -errno;
    return copy_output(guest, a[3], a[4], value, size, capacity);
}

int64_t network_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    if ((number < 41 || number > 55) && number != 288)
        return XJ_UNHANDLED;
    if (number == 41 || number == 53)
        return new_socket(guest, number, a);
    int fd = fd_socket_host(guest, (int)a[0]);
    if (fd < 0)
        return fd;
    switch (number) {
    case 42: case 49: {
        struct sockaddr_storage address = {0};
        int error = read_address(guest, a[1], a[2], &address);
        if (error)
            return error;
        int result = number == 42 ? connect(fd, (struct sockaddr *)&address, a[2])
                                  : bind(fd, (struct sockaddr *)&address, a[2]);
        return result < 0 ? -errno : 0;
    }
    case 43: case 51: case 52: case 288:
        return socket_name(guest, fd, number, a);
    case 44: case 45:
        return socket_io(guest, fd, a, number == 44);
    case 48:
        return shutdown(fd, (int)a[1]) < 0 ? -errno : 0;
    case 50:
        return listen(fd, (int)a[1]) < 0 ? -errno : 0;
    case 54: case 55:
        return socket_option(guest, fd, a, number == 54);
    default:
        return -ENOSYS;
    }
}
