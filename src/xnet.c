// SPDX-License-Identifier: Apache-2.0
#include "guest.h"
#include "xnet_abi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

enum object_kind { XNET_SOCKET_OBJECT, XNET_CANCEL_OBJECT };

struct xnet_object {
    uint64_t handle;
    enum object_kind kind;
    int fd, state, connection_result;
    uint32_t family, transport, shutdown;
    bool signaled;
};

struct xnet_state {
    struct xnet_object objects[XNET_OBJECTS];
};

static struct xnet_object *find_object(struct guest *guest, uint64_t handle)
{
    if (!guest->xnet || !handle)
        return NULL;
    struct xnet_object *object = &guest->xnet->objects[(handle - 1) % XNET_OBJECTS];
    return object->handle == handle ? object : NULL;
}

static void destroy_object(struct xnet_object *object)
{
    if (object->kind == XNET_SOCKET_OBJECT)
        close(object->fd);
    *object = (struct xnet_object){0};
}

void xnet_close(struct guest *guest)
{
    if (!guest->xnet)
        return;
    for (size_t i = 0; i < XNET_OBJECTS; i++)
        if (guest->xnet->objects[i].handle)
            destroy_object(&guest->xnet->objects[i]);
    free(guest->xnet);
    guest->xnet = NULL;
}

static int publish_object(struct guest *guest, struct xnet_object object, uint64_t destination)
{
    if (!guest->xnet)
        guest->xnet = calloc(1, sizeof(*guest->xnet));
    int error = -ENOMEM;
    if (guest->xnet) {
        error = -ENFILE;
        for (size_t i = 0; i < XNET_OBJECTS; i++) {
            struct xnet_object *entry = &guest->xnet->objects[i];
            if (entry->handle)
                continue;
            if (guest->xnet_serial >= UINT64_MAX / XNET_OBJECTS) {
                error = -EOVERFLOW;
                break;
            }
            object.handle = guest->xnet_serial++ * XNET_OBJECTS + i + 1;
            error = guest_write(guest, destination, &object.handle, sizeof(object.handle));
            if (!error) {
                *entry = object;
                return 0;
            }
            break;
        }
    }
    destroy_object(&object);
    return error;
}

static int check_header(struct guest *guest, uint64_t address, size_t size)
{
    struct xnet_header header;
    int error = guest_read(guest, &header, address, sizeof(header));
    if (error)
        return error;
    if (header.size != size || header.version != 1)
        return -EINVAL;
    return guest_check(guest, address, size, PROT_WRITE);
}

static int host_family(uint32_t family)
{
    return family == XNET_IPV4 ? AF_INET : family == XNET_IPV6 ? AF_INET6 : AF_UNSPEC;
}

static void save_endpoint(struct xnet_endpoint *result, const struct sockaddr_storage *source)
{
    *result = (struct xnet_endpoint){0};
    if (source->ss_family == AF_INET) {
        const struct sockaddr_in *ip = (const struct sockaddr_in *)source;
        result->address.family = XNET_IPV4;
        result->port = ntohs(ip->sin_port);
        memcpy(result->address.bytes, &ip->sin_addr, 4);
    } else if (source->ss_family == AF_INET6) {
        const struct sockaddr_in6 *ip = (const struct sockaddr_in6 *)source;
        result->address.family = XNET_IPV6;
        result->port = ntohs(ip->sin6_port);
        result->address.scope = ip->sin6_scope_id;
        memcpy(result->address.bytes, &ip->sin6_addr, 16);
    }
}

static int load_endpoint(struct guest *guest, uint64_t address, uint32_t family,
                         struct sockaddr_storage *storage, socklen_t *size)
{
    struct xnet_endpoint endpoint;
    int error = guest_read(guest, &endpoint, address, sizeof(endpoint));
    if (error)
        return error;
    if (endpoint.address.family != family)
        return -EAFNOSUPPORT;
    if (endpoint.reserved16 || endpoint.reserved32)
        return -EINVAL;
    memset(storage, 0, sizeof(*storage));
    if (family == XNET_IPV4) {
        const unsigned char zeros[12] = {0};
        if (endpoint.address.scope || memcmp(endpoint.address.bytes + 4, zeros, sizeof(zeros)))
            return -EINVAL;
        struct sockaddr_in *ip = (struct sockaddr_in *)storage;
        ip->sin_family = AF_INET;
        ip->sin_port = htons(endpoint.port);
        memcpy(&ip->sin_addr, endpoint.address.bytes, 4);
        *size = sizeof(*ip);
    } else {
        struct sockaddr_in6 *ip = (struct sockaddr_in6 *)storage;
        ip->sin6_family = AF_INET6;
        ip->sin6_port = htons(endpoint.port);
        ip->sin6_scope_id = endpoint.address.scope;
        memcpy(&ip->sin6_addr, endpoint.address.bytes, 16);
        *size = sizeof(*ip);
    }
    return 0;
}

static int open_socket(struct guest *guest, const struct xnet_call *call)
{
    struct xnet_open desc;
    int error = guest_read(guest, &desc, call->input, sizeof(desc));
    if (error)
        return error;
    if (desc.header.size != sizeof(desc) || desc.header.version != 1 ||
        desc.flags || desc.reserved[0] || desc.reserved[1])
        return -EINVAL;
    if (desc.interface > 1)
        return -ENODEV;
    int family = host_family(desc.family);
    if (!family)
        return -EAFNOSUPPORT;
    if (desc.transport != XNET_TCP && desc.transport != XNET_UDP)
        return -EPROTONOSUPPORT;
    int type = desc.transport == XNET_TCP ? SOCK_STREAM : SOCK_DGRAM;
    int fd = socket(family, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -errno;
    if (family == AF_INET6 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &(int){1}, sizeof(int)) < 0) {
        error = -errno;
        close(fd);
        return error;
    }
    return publish_object(guest, (struct xnet_object){.kind = XNET_SOCKET_OBJECT,
        .fd = fd, .state = XNET_CREATED, .family = desc.family, .transport = desc.transport}, call->output);
}

static uint64_t xnet_now(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool canceled(struct guest *guest, uint64_t handle)
{
    struct xnet_object *cancel = find_object(guest, handle);
    return handle && (!cancel || cancel->signaled);
}

static int retry_after_wait(struct guest *guest, const struct xnet_call *call, uint64_t start)
{
    if (canceled(guest, call->io.cancel))
        return -ECANCELED;
    if (guest_signals_interrupting(guest, guest->cpu))
        return -EINTR;
    if (!call->io.timeout)
        return -EAGAIN;
    if (call->io.timeout > 0 && xnet_now() - start >= (uint32_t)call->io.timeout)
        return -ETIMEDOUT;
    if (!threads_run(guest))
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    return 0;
}

static uint32_t socket_events(struct xnet_object *object)
{
    struct pollfd fd = {.fd = object->fd, .events = POLLIN | POLLOUT | POLLRDHUP};
    if (poll(&fd, 1, 0) < 0)
        return XNET_ERROR;
    if (object->state == XNET_CONNECTING && (fd.revents & (POLLOUT | POLLERR | POLLHUP))) {
        int error = 0;
        socklen_t bytes = sizeof(error);
        if (getsockopt(object->fd, SOL_SOCKET, SO_ERROR, &error, &bytes) < 0)
            error = errno;
        object->connection_result = -error;
        object->state = error ? XNET_FAILED : XNET_CONNECTED;
    }
    if (object->state == XNET_FAILED)
        return XNET_ERROR | XNET_CONNECTION_READY;
    if (object->state == XNET_LISTENING)
        return ((fd.revents & POLLIN) ? XNET_ACCEPTABLE : 0) |
               ((fd.revents & POLLERR) ? XNET_ERROR : 0);
    if (object->transport == XNET_TCP && object->state != XNET_CONNECTED)
        return 0;
    uint32_t events = object->state == XNET_CONNECTED ? XNET_CONNECTION_READY : 0;
    if (fd.revents & (POLLIN | POLLRDHUP))
        events |= XNET_READABLE;
    if ((fd.revents & POLLOUT) && !(object->shutdown & 2))
        events |= XNET_WRITABLE;
    if (fd.revents & POLLERR)
        events |= XNET_ERROR;
    if (fd.revents & POLLHUP)
        events |= XNET_CLOSED;
    return events;
}

static int wait_many(struct guest *guest, const struct xnet_call *call)
{
    if (call->count > XNET_WAIT_ITEMS)
        return -EINVAL;
    struct xnet_wait_item items[XNET_WAIT_ITEMS];
    size_t bytes = call->count * sizeof(*items);
    int error = guest_read(guest, items, call->output, bytes);
    if (!error)
        error = guest_check(guest, call->output, bytes, PROT_WRITE);
    if (error)
        return error;
    bool known[XNET_WAIT_ITEMS];
    for (size_t i = 0; i < call->count; i++) {
        if (items[i].header.size != sizeof(*items) || items[i].header.version != 1 ||
            items[i].events & ~511u)
            return -EINVAL;
        known[i] = find_object(guest, items[i].handle) != NULL;
    }
    uint64_t start = xnet_now();
    for (;;) {
        if (canceled(guest, call->io.cancel))
            return -ECANCELED;
        int ready = 0;
        for (size_t i = 0; i < call->count; i++) {
            struct xnet_object *object = find_object(guest, items[i].handle);
            uint32_t events = known[i] ? XNET_CLOSED : XNET_INVALID;
            if (object)
                events = object->kind == XNET_SOCKET_OBJECT ? socket_events(object) :
                         object->signaled ? XNET_DONE : 0;
            items[i].ready = events & (items[i].events | XNET_ERROR | XNET_CLOSED | XNET_INVALID);
            ready += items[i].ready != 0;
        }
        if (!ready)
            error = retry_after_wait(guest, call, start);
        if (ready || error == -EAGAIN || error == -ETIMEDOUT) {
            error = guest_write(guest, call->output, items, bytes);
            return error ? error : ready;
        }
        if (error)
            return error;
    }
}

static int connect_socket(struct guest *guest, struct xnet_object *object, const struct xnet_call *call,
                          const struct sockaddr *address, socklen_t bytes)
{
    if (object->state == XNET_CREATED || object->state == XNET_BOUND) {
        if (connect(object->fd, address, bytes) == 0) {
            object->state = XNET_CONNECTED;
            return 0;
        }
        if (errno != EINPROGRESS && errno != EINTR)
            return -errno;
        object->state = XNET_CONNECTING;
        object->connection_result = -EINPROGRESS;
    }
    uint64_t start = xnet_now();
    while (object->state == XNET_CONNECTING) {
        socket_events(object);
        if (object->state != XNET_CONNECTING)
            break;
        int error = retry_after_wait(guest, call, start);
        if (error)
            return error == -EAGAIN ? -EINPROGRESS : error;
        object = find_object(guest, call->handle);
        if (!object)
            return -ECANCELED;
    }
    if (object->state == XNET_LISTENING)
        return -EINVAL;
    return object->connection_result;
}

static int accept_socket(struct guest *guest, const struct xnet_call *call)
{
    int error = guest_check(guest, call->output, sizeof(uint64_t), PROT_WRITE);
    if (!error && call->auxiliary)
        error = guest_check(guest, call->auxiliary, sizeof(struct xnet_endpoint), PROT_WRITE);
    uint64_t start = xnet_now();
    while (!error) {
        struct xnet_object *object = find_object(guest, call->handle);
        if (!object || canceled(guest, call->io.cancel))
            return -ECANCELED;
        if (object->state != XNET_LISTENING)
            return -EINVAL;
        struct sockaddr_storage peer;
        socklen_t bytes = sizeof(peer);
        int fd = accept4(object->fd, (struct sockaddr *)&peer, &bytes, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd >= 0) {
            if (call->auxiliary) {
                struct xnet_endpoint endpoint;
                save_endpoint(&endpoint, &peer);
                error = guest_write(guest, call->auxiliary, &endpoint, sizeof(endpoint));
                if (error) {
                    close(fd);
                    return error;
                }
            }
            return publish_object(guest, (struct xnet_object){.kind = XNET_SOCKET_OBJECT,
                .fd = fd, .state = XNET_CONNECTED, .family = object->family, .transport = XNET_TCP}, call->output);
        }
        error = errno == EAGAIN ? retry_after_wait(guest, call, start) : -errno;
    }
    return error;
}

static int64_t transfer(struct guest *guest, struct xnet_object *object, const struct xnet_call *call)
{
    if (call->count > XNET_TRANSFER)
        return -EMSGSIZE;
    bool send_data = call->op == XNET_SEND || call->op == XNET_SEND_TO;
    bool datagram = call->op == XNET_SEND_TO || call->op == XNET_RECEIVE_FROM;
    if (datagram && object->transport != XNET_UDP)
        return -EOPNOTSUPP;
    struct sockaddr_storage address = {0};
    socklen_t bytes = sizeof(address);
    int error = 0;
    if (call->op == XNET_SEND_TO)
        error = load_endpoint(guest, call->auxiliary, object->family, &address, &bytes);
    if (call->op == XNET_RECEIVE_FROM)
        error = check_header(guest, call->auxiliary, sizeof(struct xnet_datagram));
    if (!error && !send_data)
        error = guest_check(guest, call->output, call->count, PROT_WRITE);
    if (error)
        return error;
    unsigned char *buffer = malloc(call->count ? call->count : 1);
    if (!buffer)
        return -ENOMEM;
    if (send_data)
        error = guest_read(guest, buffer, call->input, call->count);
    uint64_t start = xnet_now();
    int64_t result = error;
    while (!error) {
        object = find_object(guest, call->handle);
        if (!object || canceled(guest, call->io.cancel)) {
            result = -ECANCELED;
            break;
        }
        switch (call->op) {
        case XNET_SEND:
            result = send(object->fd, buffer, call->count, MSG_NOSIGNAL);
            break;
        case XNET_SEND_TO:
            result = sendto(object->fd, buffer, call->count, MSG_NOSIGNAL, (struct sockaddr *)&address, bytes);
            break;
        case XNET_RECEIVE:
            result = recv(object->fd, buffer, call->count, 0);
            break;
        default:
            result = recvfrom(object->fd, buffer, call->count, MSG_TRUNC, (struct sockaddr *)&address, &bytes);
            break;
        }
        if (result >= 0)
            break;
        result = errno == EAGAIN ? retry_after_wait(guest, call, start) : -errno;
        if (result)
            break;
    }
    if (result >= 0 && !send_data) {
        size_t copied = (uint64_t)result > call->count ? call->count : (size_t)result;
        error = guest_write(guest, call->output, buffer, copied);
        if (!error && datagram) {
            struct xnet_datagram info = {.header = {sizeof(info), 1}, .interface = 1,
                .flags = (uint64_t)result > call->count, .original_bytes = result};
            save_endpoint(&info.source, &address);
            error = guest_write(guest, call->auxiliary, &info, sizeof(info));
        }
        result = error ? error : (int64_t)copied;
    }
    free(buffer);
    return result;
}

static int query_socket(struct guest *guest, struct xnet_object *object, uint64_t output)
{
    int error = check_header(guest, output, sizeof(struct xnet_socket_info));
    if (error)
        return error;
    uint32_t events = socket_events(object);
    struct xnet_socket_info info = {.header = {sizeof(info), 1}, .state = object->state,
        .events = events, .family = object->family, .transport = object->transport,
        .interface = 1, .shutdown = object->shutdown, .connection_result = object->connection_result};
    struct sockaddr_storage address;
    socklen_t bytes = sizeof(address);
    if (getsockname(object->fd, (struct sockaddr *)&address, &bytes) == 0)
        save_endpoint(&info.local, &address);
    bytes = sizeof(address);
    if (getpeername(object->fd, (struct sockaddr *)&address, &bytes) == 0)
        save_endpoint(&info.peer, &address);
    return guest_write(guest, output, &info, sizeof(info));
}

static int64_t socket_call(struct guest *guest, struct xnet_object *object, const struct xnet_call *call)
{
    switch (call->op) {
    case XNET_BIND: case XNET_CONNECT: {
        struct sockaddr_storage address;
        socklen_t size;
        int error = load_endpoint(guest, call->input, object->family, &address, &size);
        if (error)
            return error;
        if (call->op == XNET_CONNECT)
            return connect_socket(guest, object, call, (struct sockaddr *)&address, size);
        if (bind(object->fd, (struct sockaddr *)&address, size) < 0)
            return -errno;
        object->state = XNET_BOUND;
        return 0;
    }
    case XNET_LISTEN:
        if (!call->argument || call->argument > 255)
            return -EINVAL;
        if (listen(object->fd, call->argument) < 0)
            return -errno;
        object->state = XNET_LISTENING;
        return 0;
    case XNET_ACCEPT:
        return accept_socket(guest, call);
    case XNET_SEND: case XNET_RECEIVE: case XNET_SEND_TO: case XNET_RECEIVE_FROM:
        return transfer(guest, object, call);
    case XNET_SHUTDOWN:
        if (!call->argument || call->argument > 3)
            return -EINVAL;
        if (shutdown(object->fd, call->argument - 1) < 0)
            return -errno;
        object->shutdown |= call->argument;
        return 0;
    case XNET_QUERY:
        return query_socket(guest, object, call->output);
    default:
        return -EOPNOTSUPP;
    }
}

int64_t xnet_call(struct guest *guest, uint64_t address)
{
    struct xnet_call call;
    int error = guest_read(guest, &call, address, sizeof(call));
    if (error)
        return error;
    if (call.header.size != sizeof(call) || call.header.version != 1 || call.flags ||
        call.op > XNET_WIFI_DISCONNECT || call.io.header.size != sizeof(call.io) ||
        call.io.header.version != 1 || call.io.timeout < -1 || call.io.reserved)
        return -EINVAL;
    if (call.op == XNET_CAPS) {
        error = check_header(guest, call.output, sizeof(struct xnet_capabilities));
        if (error)
            return error;
        struct xnet_capabilities info = {.header = {sizeof(info), 1}, .objects = XNET_OBJECTS,
            .wait_items = XNET_WAIT_ITEMS, .transfer_bytes = XNET_TRANSFER};
        if (!guest->options->offline) {
            info.present = 1;
            info.features = 15;
        }
        return guest_write(guest, call.output, &info, sizeof(info));
    }
    if (guest->options->offline)
        return -ENETDOWN;
    if (call.io.cancel) {
        struct xnet_object *cancel = find_object(guest, call.io.cancel);
        if (!cancel || cancel->kind != XNET_CANCEL_OBJECT)
            return -EBADF;
        if (cancel->signaled && call.op != XNET_CLOSE)
            return -ECANCELED;
    }
    switch (call.op) {
    case XNET_OPEN:
        return open_socket(guest, &call);
    case XNET_WAIT:
        return wait_many(guest, &call);
    case XNET_CANCEL_CREATE:
        return publish_object(guest, (struct xnet_object){.kind = XNET_CANCEL_OBJECT, .fd = -1}, call.output);
    default:
        break;
    }
    if (call.op > XNET_CANCEL_SIGNAL)
        return -EOPNOTSUPP;
    struct xnet_object *object = find_object(guest, call.handle);
    if (!object)
        return -EBADF;
    if (call.op == XNET_CLOSE) {
        destroy_object(object);
        return 0;
    }
    if (call.op == XNET_CANCEL_SIGNAL) {
        if (object->kind != XNET_CANCEL_OBJECT)
            return -EBADF;
        object->signaled = true;
        return 0;
    }
    return object->kind == XNET_SOCKET_OBJECT ? socket_call(guest, object, &call) : -EBADF;
}
