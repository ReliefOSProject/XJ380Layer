// SPDX-License-Identifier: Apache-2.0
#include "xnet_abi.h"

#include <errno.h>
#include <time.h>

uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

#define address(pointer) ((uintptr_t)(pointer))

static int64_t request(struct xnet_call call, const struct xnet_io *io)
{
    call.header = (struct xnet_header){sizeof(call), 1};
    call.io = io ? *io : (struct xnet_io){.header = {sizeof(call.io), 1}};
    return enter_syscall(7503, address(&call), 0, 0, 0, 0, 0);
}

int64_t xapi_NetParseAddress(const char *text, struct xnet_address *result)
{
    return enter_syscall(XJ_NET_ADDRESS, 0, address(text), address(result), 0, 0, 0);
}

int64_t xapi_NetFormatAddress(const struct xnet_address *ip, char *text, uint32_t capacity)
{
    return enter_syscall(XJ_NET_ADDRESS, 1, address(ip), address(text), capacity, 0, 0);
}

int64_t xapi_NetGetCapabilities(struct xnet_capabilities *caps)
{
    return request((struct xnet_call){.op = XNET_CAPS, .output = address(caps)}, 0);
}

int64_t xapi_NetOpen(const struct xnet_open *desc, uint64_t *handle)
{
    return request((struct xnet_call){.op = XNET_OPEN, .input = address(desc), .output = address(handle)}, 0);
}

int64_t xapi_NetBind(uint64_t handle, const struct xnet_endpoint *local)
{
    return request((struct xnet_call){.op = XNET_BIND, .handle = handle, .input = address(local)}, 0);
}

int64_t xapi_NetListen(uint64_t handle, uint32_t backlog)
{
    return request((struct xnet_call){.op = XNET_LISTEN, .handle = handle, .argument = backlog}, 0);
}

int64_t xapi_NetAccept(uint64_t listener, uint64_t *accepted, struct xnet_endpoint *peer, const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_ACCEPT, .handle = listener,
        .output = address(accepted), .auxiliary = address(peer)}, io);
}

int64_t xapi_NetConnect(uint64_t handle, const struct xnet_endpoint *peer, const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_CONNECT, .handle = handle, .input = address(peer)}, io);
}

int64_t xapi_NetSend(uint64_t handle, const void *data, uint64_t size, const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_SEND, .handle = handle, .input = address(data), .count = size}, io);
}

int64_t xapi_NetReceive(uint64_t handle, void *data, uint64_t size, const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_RECEIVE, .handle = handle, .output = address(data), .count = size}, io);
}

int64_t xapi_NetSendTo(uint64_t handle, const struct xnet_endpoint *peer, const void *data, uint64_t size,
                       const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_SEND_TO, .handle = handle, .input = address(data),
        .auxiliary = address(peer), .count = size}, io);
}

int64_t xapi_NetReceiveFrom(uint64_t handle, void *data, uint64_t size, struct xnet_datagram *info,
                            const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_RECEIVE_FROM, .handle = handle, .output = address(data),
        .auxiliary = address(info), .count = size}, io);
}

int64_t xapi_NetShutdown(uint64_t handle, uint32_t direction)
{
    return request((struct xnet_call){.op = XNET_SHUTDOWN, .handle = handle, .argument = direction}, 0);
}

int64_t xapi_NetQuery(uint64_t handle, struct xnet_socket_info *info)
{
    return request((struct xnet_call){.op = XNET_QUERY, .handle = handle, .output = address(info)}, 0);
}

int64_t xapi_NetClose(uint64_t handle)
{
    return request((struct xnet_call){.op = XNET_CLOSE, .handle = handle}, 0);
}

int64_t xapi_NetWaitMany(struct xnet_wait_item *items, uint32_t count, const struct xnet_io *io)
{
    return request((struct xnet_call){.op = XNET_WAIT, .output = address(items), .count = count}, io);
}

int64_t xapi_NetCreateCancel(uint64_t *handle)
{
    return request((struct xnet_call){.op = XNET_CANCEL_CREATE, .output = address(handle)}, 0);
}

int64_t xapi_NetSignalCancel(uint64_t handle)
{
    return request((struct xnet_call){.op = XNET_CANCEL_SIGNAL, .handle = handle}, 0);
}

int64_t xapi_NetResolveStart(const struct xnet_resolve *desc, uint64_t *handle)
{
    return request((struct xnet_call){.op = XNET_RESOLVE_START, .input = address(desc), .output = address(handle)}, 0);
}

int64_t xapi_NetResolveGetResult(uint64_t handle, struct xnet_endpoint *results, uint32_t count, uint32_t *required)
{
    return request((struct xnet_call){.op = XNET_RESOLVE_RESULT, .handle = handle,
        .output = address(results), .auxiliary = address(required), .count = count}, 0);
}

int64_t xapi_NetEnumInterfaces(uint32_t *ids, uint32_t count, uint32_t *required)
{
    return request((struct xnet_call){.op = XNET_ENUM, .output = address(ids),
        .auxiliary = address(required), .count = count}, 0);
}

int64_t xapi_NetGetInterfaceInfo(uint32_t id, struct xnet_interface_info *info)
{
    return request((struct xnet_call){.op = XNET_INTERFACE, .argument = id, .output = address(info)}, 0);
}

int64_t xapi_NetGetInterfaceAddresses(uint32_t id, struct xnet_interface_address *results, uint32_t count,
                                     uint32_t *required)
{
    return request((struct xnet_call){.op = XNET_ADDRESSES, .argument = id, .output = address(results),
        .auxiliary = address(required), .count = count}, 0);
}

int64_t xapi_NetGetDnsConfig(struct xnet_dns_config *config)
{
    return request((struct xnet_call){.op = XNET_DNS_GET, .output = address(config)}, 0);
}

int64_t xapi_NetSetTcpOptions(uint64_t handle, const struct xnet_tcp_options *options)
{
    return request((struct xnet_call){.op = XNET_TCP_SET, .handle = handle, .input = address(options)}, 0);
}

int64_t xapi_NetGetTcpOptions(uint64_t handle, struct xnet_tcp_options *options)
{
    return request((struct xnet_call){.op = XNET_TCP_GET, .handle = handle, .output = address(options)}, 0);
}

int64_t xapi_NetSetUdpOptions(uint64_t handle, const struct xnet_udp_options *options)
{
    return request((struct xnet_call){.op = XNET_UDP_SET, .handle = handle, .input = address(options)}, 0);
}

int64_t xapi_NetGetUdpOptions(uint64_t handle, struct xnet_udp_options *options)
{
    return request((struct xnet_call){.op = XNET_UDP_GET, .handle = handle, .output = address(options)}, 0);
}

int64_t xapi_NetApplyInterfaceConfig(const void *config)
{
    return request((struct xnet_call){.op = XNET_CONFIG_APPLY, .input = address(config)}, 0);
}

int64_t xapi_NetApplyDnsConfig(const void *config)
{
    return request((struct xnet_call){.op = XNET_DNS_APPLY, .input = address(config)}, 0);
}

int64_t xapi_NetGetSavedConfig(void *config)
{
    return request((struct xnet_call){.op = XNET_CONFIG_READ, .output = address(config)}, 0);
}

int64_t xapi_NetSaveConfig(const void *config)
{
    return request((struct xnet_call){.op = XNET_CONFIG_SAVE, .input = address(config)}, 0);
}

int64_t xapi_NetReloadConfig(void)
{
    return request((struct xnet_call){.op = XNET_CONFIG_RELOAD}, 0);
}

int64_t xapi_NetGetConfigStatus(void *status)
{
    return request((struct xnet_call){.op = XNET_CONFIG_STATUS, .output = address(status)}, 0);
}

int64_t xapi_NetWatchCreate(uint32_t id, uint64_t *handle)
{
    return request((struct xnet_call){.op = XNET_WATCH_CREATE, .argument = id, .output = address(handle)}, 0);
}

int64_t xapi_NetWatchRead(uint64_t handle, void *change)
{
    return request((struct xnet_call){.op = XNET_WATCH_READ, .handle = handle, .output = address(change)}, 0);
}

int64_t xapi_NetWifiGetStatus(void *status)
{
    return request((struct xnet_call){.op = XNET_WIFI_STATUS, .output = address(status)}, 0);
}

int64_t xapi_NetWifiScan(void)
{
    return request((struct xnet_call){.op = XNET_WIFI_SCAN}, 0);
}

int64_t xapi_NetWifiConnect(const void *config)
{
    return request((struct xnet_call){.op = XNET_WIFI_CONNECT, .input = address(config)}, 0);
}

int64_t xapi_NetWifiDisconnect(void)
{
    return request((struct xnet_call){.op = XNET_WIFI_DISCONNECT}, 0);
}

static uint64_t milliseconds(void)
{
    struct timespec now = {0};
    enter_syscall(228, CLOCK_MONOTONIC, address(&now), 0, 0, 0, 0);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int64_t xapi_NetSendAll(uint64_t handle, const void *data, uint64_t size, const struct xnet_io *io, uint64_t *sent)
{
    if (!sent || (size && !data))
        return -EINVAL;
    *sent = 0;
    struct xnet_socket_info info = {.header = {sizeof(info), 1}};
    int64_t result = xapi_NetQuery(handle, &info);
    if (result)
        return result;
    if (info.transport != XNET_TCP)
        return -EOPNOTSUPP;
    struct xnet_io options = io ? *io : (struct xnet_io){.header = {sizeof(options), 1}};
    int timeout = options.timeout;
    uint64_t start = timeout > 0 ? milliseconds() : 0;
    const unsigned char *bytes = data;
    while (*sent < size) {
        if (timeout > 0) {
            uint64_t elapsed = milliseconds() - start;
            if (elapsed >= (uint32_t)timeout)
                return -ETIMEDOUT;
            options.timeout = timeout - (int)elapsed;
        }
        uint64_t chunk = size - *sent;
        if (chunk > XNET_TRANSFER)
            chunk = XNET_TRANSFER;
        result = xapi_NetSend(handle, bytes + *sent, chunk, &options);
        if (result <= 0)
            return result ? result : -EPIPE;
        *sent += result;
    }
    return 0;
}
