// SPDX-License-Identifier: Apache-2.0
#include "guest.h"
#include "xnet_abi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

enum object_kind { XNET_SOCKET_OBJECT, XNET_CANCEL_OBJECT, XNET_RESOLVER_OBJECT };

struct resolve_job {
    _Atomic unsigned refs;
    _Atomic int status;
    char name[254];
    int family;
    uint16_t port;
    uint64_t done_at;
    struct xnet_endpoint endpoint;
};

static _Atomic unsigned active_resolvers;

struct xnet_object {
    uint64_t handle;
    enum object_kind kind;
    int fd, state, connection_result;
    uint32_t family, transport, shutdown;
    bool signaled;
    struct resolve_job *resolver;
    uint64_t deadline, cancel;
    int resolve_result;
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

static void release_resolver(struct resolve_job *job)
{
    if (atomic_fetch_sub(&job->refs, 1) == 1)
        free(job);
}

bool xnet_busy(void)
{
    return atomic_load(&active_resolvers) != 0;
}

static void destroy_object(struct xnet_object *object)
{
    if (object->kind == XNET_SOCKET_OBJECT)
        close(object->fd);
    if (object->kind == XNET_RESOLVER_OBJECT)
        release_resolver(object->resolver);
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
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool canceled(struct guest *guest, uint64_t handle)
{
    struct xnet_object *cancel = find_object(guest, handle);
    return handle && (!cancel || cancel->signaled);
}

static void *resolve_worker(void *value)
{
    struct resolve_job *job = value;
    struct addrinfo hints = {.ai_family = job->family, .ai_socktype = SOCK_STREAM}, *entries;
    int error = getaddrinfo(job->name, NULL, &hints, &entries);
    int status;
    if (!error) {
        struct sockaddr_storage address = {0};
        memcpy(&address, entries->ai_addr, entries->ai_addrlen);
        save_endpoint(&job->endpoint, &address);
        job->endpoint.port = job->port;
        freeaddrinfo(entries);
        status = 0;
    } else {
        switch (error) {
        case EAI_AGAIN: status = -EAGAIN; break;
        case EAI_MEMORY: status = -ENOMEM; break;
        case EAI_SYSTEM: status = -errno; break;
        default: status = -ENOENT; break;
        }
    }
    job->done_at = xnet_now();
    atomic_store(&job->status, status);
    release_resolver(job);
    atomic_fetch_sub(&active_resolvers, 1);
    return NULL;
}

static int start_resolver(struct guest *guest, const struct xnet_call *call)
{
    struct xnet_resolve desc;
    int error = guest_read(guest, &desc, call->input, sizeof(desc));
    if (error)
        return error;
    if (desc.header.size != sizeof(desc) || desc.header.version != 1 || desc.reserved16 ||
        desc.reserved[0] || desc.reserved[1] || !desc.timeout || desc.timeout > INT_MAX)
        return -EINVAL;
    if (desc.interface > 1)
        return -ENODEV;
    if (desc.family > XNET_IPV6)
        return -EAFNOSUPPORT;
    if (desc.cancel) {
        struct xnet_object *cancel = find_object(guest, desc.cancel);
        if (!cancel || cancel->kind != XNET_CANCEL_OBJECT)
            return -EBADF;
        if (cancel->signaled)
            return -ECANCELED;
    }
    error = guest_check(guest, call->output, sizeof(uint64_t), PROT_WRITE);
    if (error)
        return error;
    if (atomic_load(&active_resolvers) >= 8)
        return -EAGAIN;
    struct resolve_job *job = calloc(1, sizeof(*job));
    if (!job)
        return -ENOMEM;
    error = guest_string(guest, desc.name, job->name, sizeof(job->name));
    if (error || !job->name[0]) {
        free(job);
        return error ? error : -EINVAL;
    }
    job->family = desc.family ? host_family(desc.family) : AF_INET;
    job->port = desc.port;
    atomic_init(&job->refs, 2);
    atomic_init(&job->status, -EINPROGRESS);
    pthread_attr_t attr;
    error = pthread_attr_init(&attr);
    if (error) {
        free(job);
        return -error;
    }
    error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    uint64_t deadline = xnet_now() + desc.timeout;
    if (!error) {
        pthread_t thread;
        atomic_fetch_add(&active_resolvers, 1);
        error = pthread_create(&thread, &attr, resolve_worker, job);
        if (error)
            atomic_fetch_sub(&active_resolvers, 1);
    }
    pthread_attr_destroy(&attr);
    if (error) {
        free(job);
        return -error;
    }
    return publish_object(guest, (struct xnet_object){.kind = XNET_RESOLVER_OBJECT, .resolver = job,
        .deadline = deadline, .cancel = desc.cancel, .resolve_result = -EINPROGRESS}, call->output);
}

static int resolve_status(struct guest *guest, struct xnet_object *object)
{
    if (object->resolve_result == -EINPROGRESS) {
        int result = atomic_load(&object->resolver->status);
        if (canceled(guest, object->cancel))
            result = -ECANCELED;
        else if (result != -EINPROGRESS && object->resolver->done_at > object->deadline)
            result = -ETIMEDOUT;
        else if (result == -EINPROGRESS && xnet_now() >= object->deadline)
            result = -ETIMEDOUT;
        object->resolve_result = result;
    }
    return object->resolve_result;
}

static int write_array(struct guest *guest, const struct xnet_call *call, const void *values,
                       uint32_t count, size_t element)
{
    int error = guest_write(guest, call->auxiliary, &count, sizeof(count));
    if (error)
        return error;
    if (call->count < count)
        return -ENOBUFS;
    return guest_write(guest, call->output, values, count * element);
}

static int resolver_result(struct guest *guest, struct xnet_object *object, const struct xnet_call *call)
{
    int status = resolve_status(guest, object);
    if (status)
        return status == -EINPROGRESS ? -EAGAIN : status;
    const struct xnet_endpoint *endpoint = &object->resolver->endpoint;
    return write_array(guest, call, endpoint, 1, sizeof(*endpoint));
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
            if (object) {
                switch (object->kind) {
                case XNET_SOCKET_OBJECT: events = socket_events(object); break;
                case XNET_CANCEL_OBJECT: events = object->signaled ? XNET_DONE : 0; break;
                case XNET_RESOLVER_OBJECT: {
                    int status = resolve_status(guest, object);
                    events = status == -EINPROGRESS ? 0 : XNET_DONE | (status ? XNET_ERROR : 0);
                    break;
                }
                }
            }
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

static int get_socket_option(int fd, int level, int option, uint32_t *value)
{
    socklen_t bytes = sizeof(*value);
    return getsockopt(fd, level, option, value, &bytes) < 0 ? -errno : 0;
}

static int set_socket_option(int fd, int level, int option, uint32_t value)
{
    return setsockopt(fd, level, option, &value, sizeof(value)) < 0 ? -errno : 0;
}

static int socket_options(struct guest *guest, struct xnet_object *object, const struct xnet_call *call)
{
    bool tcp = call->op == XNET_TCP_SET || call->op == XNET_TCP_GET;
    bool set = call->op == XNET_TCP_SET || call->op == XNET_UDP_SET;
    if (object->transport != (tcp ? XNET_TCP : XNET_UDP))
        return -EOPNOTSUPP;
    uint64_t address = set ? call->input : call->output;
    size_t size = tcp ? sizeof(struct xnet_tcp_options) : sizeof(struct xnet_udp_options);
    union {
        struct xnet_tcp_options tcp;
        struct xnet_udp_options udp;
        struct xnet_header header;
    } options = {0};
    int error = guest_read(guest, &options, address, size);
    if (error)
        return error;
    if (options.header.size != size || options.header.version != 1)
        return -EINVAL;
    if (tcp) {
        struct xnet_tcp_options *opt = &options.tcp;
        if (opt->reserved || (set && (opt->no_delay > 1 || opt->keepalive > 1 ||
            opt->idle_ms > 32767000 || opt->interval_ms > 32767000 || opt->count > 127)))
            return -EINVAL;
        const int levels[] = {IPPROTO_TCP, SOL_SOCKET, IPPROTO_TCP, IPPROTO_TCP, IPPROTO_TCP};
        const int names[] = {TCP_NODELAY, SO_KEEPALIVE, TCP_KEEPIDLE, TCP_KEEPINTVL, TCP_KEEPCNT};
        uint32_t *fields[] = {&opt->no_delay, &opt->keepalive, &opt->idle_ms, &opt->interval_ms, &opt->count};
        if (set) {
            opt->idle_ms = (opt->idle_ms + 999) / 1000;
            opt->interval_ms = (opt->interval_ms + 999) / 1000;
        }
        for (size_t i = 0; i < sizeof(names) / sizeof(*names) && !error; i++) {
            if (!set)
                error = get_socket_option(object->fd, levels[i], names[i], fields[i]);
            else if (i < 2 || *fields[i])
                error = set_socket_option(object->fd, levels[i], names[i], *fields[i]);
        }
        if (!set) {
            opt->idle_ms *= 1000;
            opt->interval_ms *= 1000;
        }
    } else {
        if (options.udp.reserved || (set && options.udp.broadcast > 1))
            return -EINVAL;
        error = set ? set_socket_option(object->fd, SOL_SOCKET, SO_BROADCAST, options.udp.broadcast) :
                      get_socket_option(object->fd, SOL_SOCKET, SO_BROADCAST, &options.udp.broadcast);
    }
    return error || set ? error : guest_write(guest, address, &options, size);
}

static int interface_addresses(struct guest *guest, const struct xnet_call *call)
{
    struct ifaddrs *addresses;
    if (getifaddrs(&addresses) < 0)
        return -errno;
    struct xnet_interface_address values[8] = {0};
    uint32_t count = 0;
    for (struct ifaddrs *it = addresses; it && count < sizeof(values) / sizeof(*values); it = it->ifa_next) {
        if (!it->ifa_addr || !(it->ifa_flags & IFF_UP) || !it->ifa_netmask)
            continue;
        int family = it->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6)
            continue;
        struct sockaddr_storage address = {0}, mask = {0};
        size_t size = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
        memcpy(&address, it->ifa_addr, size);
        memcpy(&mask, it->ifa_netmask, size);
        struct xnet_endpoint endpoint, netmask;
        save_endpoint(&endpoint, &address);
        save_endpoint(&netmask, &mask);
        values[count].address = endpoint.address;
        for (size_t i = 0; i < sizeof(netmask.address.bytes); i++)
            values[count].prefix += __builtin_popcount(netmask.address.bytes[i]);
        count++;
    }
    freeifaddrs(addresses);
    return write_array(guest, call, values, count, sizeof(*values));
}

static int interface_call(struct guest *guest, const struct xnet_call *call)
{
    if (call->argument > 1)
        return -ENODEV;
    if (call->op == XNET_ENUM)
        return write_array(guest, call, &(uint32_t){1}, 1, sizeof(uint32_t));
    if (call->op == XNET_ADDRESSES)
        return interface_addresses(guest, call);
    if (call->op == XNET_DNS_GET) {
        struct xnet_dns_config config = {.header = {sizeof(config), 1}, .interface = 1, .method = 1};
        int error = check_header(guest, call->output, sizeof(config));
        return error ? error : guest_write(guest, call->output, &config, sizeof(config));
    }
    struct xnet_interface_info info = {.header = {sizeof(info), 1}, .id = 1, .flags = 3,
        .name = "host", .generation = 1};
    int error = check_header(guest, call->output, sizeof(info));
    return error ? error : guest_write(guest, call->output, &info, sizeof(info));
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
    case XNET_TCP_GET: case XNET_TCP_SET: case XNET_UDP_GET: case XNET_UDP_SET:
        return socket_options(guest, object, call);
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
            info.features = 255;
            info.dns_results = 1;
            info.interfaces = 1;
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
    case XNET_RESOLVE_START:
        return start_resolver(guest, &call);
    case XNET_ENUM: case XNET_INTERFACE: case XNET_ADDRESSES: case XNET_DNS_GET:
        return interface_call(guest, &call);
    case XNET_BIND: case XNET_LISTEN: case XNET_ACCEPT: case XNET_CONNECT:
    case XNET_SEND: case XNET_RECEIVE: case XNET_SEND_TO: case XNET_RECEIVE_FROM:
    case XNET_SHUTDOWN: case XNET_QUERY: case XNET_CLOSE: case XNET_CANCEL_SIGNAL:
    case XNET_RESOLVE_RESULT: case XNET_TCP_GET: case XNET_TCP_SET:
    case XNET_UDP_GET: case XNET_UDP_SET:
        break;
    default:
        return -EOPNOTSUPP;
    }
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
    if (call.op == XNET_RESOLVE_RESULT)
        return object->kind == XNET_RESOLVER_OBJECT ? resolver_result(guest, object, &call) : -EBADF;
    return object->kind == XNET_SOCKET_OBJECT ? socket_call(guest, object, &call) : -EBADF;
}

int xnet_address_call(struct guest *guest, const uint64_t a[6])
{
    char text[INET6_ADDRSTRLEN + 12];
    struct xnet_address address = {0};
    if (!a[0]) {
        int error = guest_string(guest, a[1], text, sizeof(text));
        if (error)
            return error;
        char *scope = strchr(text, '%');
        if (scope) {
            *scope++ = 0;
            if (!*scope || strspn(scope, "0123456789") != strlen(scope))
                return -EINVAL;
            unsigned long id = strtoul(scope, NULL, 10);
            if (id > UINT32_MAX)
                return -EINVAL;
            address.scope = id;
        }
        if (!scope && inet_pton(AF_INET, text, address.bytes) == 1)
            address.family = XNET_IPV4;
        else if (inet_pton(AF_INET6, text, address.bytes) == 1)
            address.family = XNET_IPV6;
        else
            return -EINVAL;
        return guest_write(guest, a[2], &address, sizeof(address));
    }
    if (a[0] != 1)
        return -EINVAL;
    int error = guest_read(guest, &address, a[1], sizeof(address));
    if (error)
        return error;
    int family = host_family(address.family);
    if (!family || (family == AF_INET && address.scope))
        return -EINVAL;
    if (!inet_ntop(family, address.bytes, text, sizeof(text)))
        return -errno;
    size_t length = strlen(text);
    if (address.scope)
        length += snprintf(text + length, sizeof(text) - length, "%%%u", address.scope);
    if (length + 1 > a[3])
        return -ENOSPC;
    return guest_write(guest, a[2], text, length + 1);
}
