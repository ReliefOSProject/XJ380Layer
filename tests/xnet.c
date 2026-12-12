// SPDX-License-Identifier: Apache-2.0
#include "../src/xnet_abi.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#define ADDRESS(x) ((uint64_t)(uintptr_t)(x))

static long syscall3(long nr, uint64_t a, uint64_t b, uint64_t c)
{
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return nr;
}

static long invoke(struct xnet_call call)
{
    call.header = (struct xnet_header){sizeof(call), 1};
    call.io.header = (struct xnet_header){sizeof(call.io), 1};
    return syscall3(7503, ADDRESS(&call), 0, 0);
}

static uint64_t open_socket(int family, int transport)
{
    struct xnet_open desc = {.header = {sizeof(desc), 1}, .family = family, .transport = transport};
    uint64_t socket = 0;
    return invoke((struct xnet_call){.op = XNET_OPEN, .input = ADDRESS(&desc), .output = ADDRESS(&socket)})
        ? 0 : socket;
}

static const struct xnet_endpoint loopback = {.address = {.family = XNET_IPV4, .bytes = {127, 0, 0, 1}}};

static int bind_socket(uint64_t socket, struct xnet_socket_info *info, const struct xnet_endpoint *endpoint)
{
    if (invoke((struct xnet_call){.op = XNET_BIND, .handle = socket, .input = ADDRESS(endpoint)}))
        return -1;
    info->header = (struct xnet_header){sizeof(*info), 1};
    return invoke((struct xnet_call){.op = XNET_QUERY, .handle = socket, .output = ADDRESS(info)});
}

static unsigned char outgoing[XNET_TRANSFER], incoming[XNET_TRANSFER];

static int tcp(void)
{
    uint64_t server = open_socket(XNET_IPV4, XNET_TCP), client = open_socket(XNET_IPV4, XNET_TCP);
    struct xnet_socket_info info;
    if (!server || !client || bind_socket(server, &info, &loopback) || !info.local.port ||
        invoke((struct xnet_call){.op = XNET_LISTEN, .handle = server, .argument = 4}) ||
        invoke((struct xnet_call){.op = XNET_CONNECT, .handle = client, .input = ADDRESS(&info.local),
                                  .io.timeout = 1000}))
        return 2;
    struct xnet_tcp_options options = {.header = {sizeof(options), 1}, .no_delay = 1,
        .keepalive = 1, .idle_ms = 4000, .interval_ms = 2000, .count = 3};
    if (invoke((struct xnet_call){.op = XNET_TCP_SET, .handle = client, .input = ADDRESS(&options)}) ||
        invoke((struct xnet_call){.op = XNET_TCP_GET, .handle = client, .output = ADDRESS(&options)}) ||
        options.no_delay != 1 || options.keepalive != 1 || options.idle_ms != 4000 ||
        options.interval_ms != 2000 || options.count != 3)
        return 16;
    struct xnet_wait_item item = {.header = {sizeof(item), 1}, .handle = server, .events = XNET_ACCEPTABLE, .tag = 17};
    if (invoke((struct xnet_call){.op = XNET_WAIT, .output = ADDRESS(&item), .count = 1}) != 1 ||
        item.ready != XNET_ACCEPTABLE || item.tag != 17)
        return 3;
    uint64_t accepted;
    struct xnet_endpoint peer;
    if (invoke((struct xnet_call){.op = XNET_ACCEPT, .handle = server, .output = ADDRESS(&accepted),
                                  .auxiliary = ADDRESS(&peer)}) || !peer.port || peer.address.bytes[0] != 127)
        return 4;
    for (size_t i = 0; i < sizeof(outgoing); ++i)
        outgoing[i] = (unsigned char)(i * 13);
    for (size_t offset = 0; offset < sizeof(outgoing);) {
        long sent = invoke((struct xnet_call){.op = XNET_SEND, .handle = client, .input = ADDRESS(outgoing + offset),
                                             .count = sizeof(outgoing) - offset, .io.timeout = 1000});
        if (sent <= 0)
            return 5;
        size_t end = offset + sent;
        while (offset < end) {
            long received = invoke((struct xnet_call){.op = XNET_RECEIVE, .handle = accepted,
                .output = ADDRESS(incoming + offset), .count = end - offset, .io.timeout = 1000});
            if (received <= 0)
                return 6;
            offset += received;
        }
    }
    for (size_t i = 0; i < sizeof(incoming); ++i)
        if (incoming[i] != outgoing[i])
            return 7;
    if (invoke((struct xnet_call){.op = XNET_SEND, .handle = client, .count = XNET_TRANSFER + 1}) != -EMSGSIZE ||
        invoke((struct xnet_call){.op = XNET_SHUTDOWN, .handle = client, .argument = 2}) ||
        invoke((struct xnet_call){.op = XNET_RECEIVE, .handle = accepted, .output = ADDRESS(incoming),
                                  .count = 1, .io.timeout = 1000}))
        return 8;
    long child = syscall3(57, 0, 0, 0);
    if (!child) {
        int status = invoke((struct xnet_call){.op = XNET_QUERY, .handle = server, .output = ADDRESS(&info)}) != -EBADF;
        syscall3(60, status, 0, 0);
    }
    int status;
    if (child < 0 || syscall3(61, child, ADDRESS(&status), 0) != child || status ||
        invoke((struct xnet_call){.op = XNET_CLOSE, .handle = server}) ||
        invoke((struct xnet_call){.op = XNET_CLOSE, .handle = server}) != -EBADF)
        return 9;
    return 0;
}

static int udp(int family, const struct xnet_endpoint *endpoint)
{
    uint64_t receiver = open_socket(family, XNET_UDP), sender = open_socket(family, XNET_UDP);
    struct xnet_socket_info info;
    if (!receiver || !sender || bind_socket(receiver, &info, endpoint))
        return 10;
    struct xnet_udp_options options = {.header = {sizeof(options), 1}, .broadcast = 1};
    if (invoke((struct xnet_call){.op = XNET_UDP_SET, .handle = sender, .input = ADDRESS(&options)}) ||
        invoke((struct xnet_call){.op = XNET_UDP_GET, .handle = sender, .output = ADDRESS(&options)}) ||
        options.broadcast != 1)
        return 17;
    struct xnet_datagram datagram = {.header = {sizeof(datagram), 1}};
    struct xnet_call read = {.op = XNET_RECEIVE_FROM, .handle = receiver, .output = ADDRESS(incoming),
                             .auxiliary = ADDRESS(&datagram), .count = 2};
    if (invoke(read) != -EAGAIN || invoke((struct xnet_call){.op = XNET_SEND_TO, .handle = sender,
            .input = ADDRESS("udp"), .auxiliary = ADDRESS(&info.local), .count = 3}) != 3)
        return 11;
    read.io.timeout = 1000;
    if (invoke(read) != 2 || incoming[0] != 'u' || incoming[1] != 'd' || !datagram.flags ||
        datagram.original_bytes != 3 || !datagram.source.port)
        return 12;
    uint64_t cancel;
    if (invoke((struct xnet_call){.op = XNET_CANCEL_CREATE, .output = ADDRESS(&cancel)}) ||
        invoke((struct xnet_call){.op = XNET_CANCEL_SIGNAL, .handle = cancel}))
        return 13;
    read.io.cancel = cancel;
    return invoke(read) == -ECANCELED ? 0 : 14;
}

static int test_resolver(void)
{
    uint64_t handle = 0;
    struct xnet_resolve desc = {.header = {sizeof(desc), 1}, .name = ADDRESS("localhost"),
        .family = XNET_IPV4, .port = 3471, .timeout = 1000};
    if (invoke((struct xnet_call){.op = XNET_RESOLVE_START, .input = ADDRESS(&desc), .output = ADDRESS(&handle)}) ||
        !handle)
        return 18;
    struct xnet_wait_item item = {.header = {sizeof(item), 1}, .handle = handle, .events = XNET_DONE};
    if (invoke((struct xnet_call){.op = XNET_WAIT, .output = ADDRESS(&item), .count = 1,
                                 .io.timeout = 1000}) != 1 || item.ready != XNET_DONE)
        return 19;
    uint32_t required = 0;
    struct xnet_endpoint endpoint = {0};
    struct xnet_call result = {.op = XNET_RESOLVE_RESULT, .handle = handle, .output = ADDRESS(&endpoint),
                               .auxiliary = ADDRESS(&required)};
    if (invoke(result) != -ENOBUFS || required != 1)
        return 20;
    result.count = 1;
    if (invoke(result) || endpoint.address.family != XNET_IPV4 || endpoint.address.bytes[0] != 127 ||
        endpoint.port != 3471)
        return 21;
    uint32_t interface = 0;
    if (invoke((struct xnet_call){.op = XNET_ENUM, .output = ADDRESS(&interface), .count = 1,
                                  .auxiliary = ADDRESS(&required)}) || interface != 1 || required != 1)
        return 22;
    struct xnet_interface_address addresses[8];
    if (invoke((struct xnet_call){.op = XNET_ADDRESSES, .argument = interface, .count = 8,
            .output = ADDRESS(addresses), .auxiliary = ADDRESS(&required)}) || !required || required > 8)
        return 23;
    return 0;
}

void _start(int argc)
{
    struct xnet_capabilities caps = {.header = {sizeof(caps), 1}};
    bool offline = argc > 1;
    int status = 0;
    if (invoke((struct xnet_call){.op = XNET_CAPS, .output = ADDRESS(&caps)}) ||
        caps.present == offline || caps.transfer_bytes != sizeof(outgoing))
        status = 1;
    else if (offline) {
        struct xnet_open desc = {.header = {sizeof(desc), 1}, .family = XNET_IPV4, .transport = XNET_TCP};
        status = invoke((struct xnet_call){.op = XNET_OPEN, .input = ADDRESS(&desc)}) == -ENETDOWN ? 0 : 15;
    } else {
        const struct xnet_endpoint ip6 = {.address = {.family = XNET_IPV6, .bytes = {[15] = 1}}};
        status = tcp();
        if (!status)
            status = udp(XNET_IPV4, &loopback);
        if (!status)
            status = udp(XNET_IPV6, &ip6);
        if (!status)
            status = test_resolver();
    }
    syscall3(60, status, 0, 0);
    __builtin_unreachable();
}
