// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_XNET_ABI_H
#define XJ380LAYER_XNET_ABI_H

#include <stdint.h>

#define XJ_NET_ADDRESS UINT64_C(0xfffff006)

enum xnet_operation {
    XNET_CAPS, XNET_OPEN, XNET_BIND, XNET_LISTEN, XNET_ACCEPT, XNET_CONNECT,
    XNET_SEND, XNET_RECEIVE, XNET_SEND_TO, XNET_RECEIVE_FROM, XNET_SHUTDOWN,
    XNET_QUERY, XNET_CLOSE, XNET_WAIT, XNET_CANCEL_CREATE, XNET_CANCEL_SIGNAL,
    XNET_RESOLVE_START, XNET_RESOLVE_RESULT, XNET_ENUM, XNET_INTERFACE,
    XNET_ADDRESSES, XNET_DNS_GET, XNET_CONFIG_APPLY, XNET_DNS_APPLY,
    XNET_WATCH_CREATE, XNET_WATCH_READ, XNET_TCP_SET, XNET_TCP_GET,
    XNET_UDP_SET, XNET_UDP_GET, XNET_CONFIG_READ, XNET_CONFIG_SAVE,
    XNET_CONFIG_RELOAD, XNET_CONFIG_STATUS, XNET_WIFI_STATUS, XNET_WIFI_SCAN,
    XNET_WIFI_CONNECT, XNET_WIFI_DISCONNECT,
};

enum { XNET_IPV4 = 1, XNET_IPV6 = 2, XNET_TCP = 1, XNET_UDP = 2 };
enum { XNET_CREATED = 1, XNET_BOUND, XNET_LISTENING, XNET_CONNECTING, XNET_CONNECTED, XNET_FAILED };
enum {
    XNET_READABLE = 1, XNET_WRITABLE = 2, XNET_ACCEPTABLE = 4, XNET_CONNECTION_READY = 8,
    XNET_DONE = 16, XNET_CHANGED = 32, XNET_ERROR = 64, XNET_CLOSED = 128, XNET_INVALID = 256,
};
enum { XNET_OBJECTS = 256, XNET_WAIT_ITEMS = 64, XNET_TRANSFER = 256 * 1024 };

struct xnet_header {
    uint32_t size, version;
};

struct xnet_io {
    struct xnet_header header;
    int32_t timeout;
    uint32_t reserved;
    uint64_t cancel;
};

struct xnet_call {
    struct xnet_header header;
    uint32_t op, flags;
    uint64_t handle, input, output, auxiliary, count, argument;
    struct xnet_io io;
};

struct xnet_address {
    uint32_t family, scope;
    unsigned char bytes[16];
};

struct xnet_endpoint {
    struct xnet_address address;
    uint16_t port, reserved16;
    uint32_t reserved32;
};

struct xnet_open {
    struct xnet_header header;
    uint32_t family, transport, interface, flags;
    uint64_t reserved[2];
};

struct xnet_capabilities {
    struct xnet_header header;
    uint32_t present, objects;
    uint64_t features;
    uint32_t wait_items, transfer_bytes, dns_results, interfaces;
    uint64_t reserved[2];
};

struct xnet_socket_info {
    struct xnet_header header;
    uint32_t state, events, family, transport, interface, shutdown;
    int64_t connection_result;
    struct xnet_endpoint local, peer;
    uint64_t reserved[2];
};

struct xnet_datagram {
    struct xnet_header header;
    uint32_t interface, flags;
    uint64_t original_bytes;
    struct xnet_endpoint source;
};

struct xnet_wait_item {
    struct xnet_header header;
    uint64_t handle;
    uint32_t events, ready;
    uint64_t tag;
};

struct xnet_resolve {
    struct xnet_header header;
    uint64_t name;
    uint32_t family, interface;
    uint16_t port, reserved16;
    uint32_t timeout;
    uint64_t cancel, reserved[2];
};

struct xnet_interface_info {
    struct xnet_header header;
    uint32_t id, flags, mtu, ipv4_method, dhcp_state, connectivity;
    unsigned char hardware[8];
    char name[16];
    uint64_t generation;
    struct xnet_address gateway;
};

struct xnet_interface_address {
    struct xnet_address address;
    uint32_t prefix, reserved;
};

struct xnet_dns_config {
    struct xnet_header header;
    uint32_t interface, method, server_count, reserved;
    struct xnet_address servers[2];
};

struct xnet_tcp_options {
    struct xnet_header header;
    uint32_t no_delay, keepalive, idle_ms, interval_ms, count, reserved;
};

struct xnet_udp_options {
    struct xnet_header header;
    uint32_t broadcast, reserved;
};

_Static_assert(sizeof(struct xnet_call) == 88, "XNet syscall envelope");
_Static_assert(sizeof(struct xnet_endpoint) == 32, "XNet endpoint");
_Static_assert(sizeof(struct xnet_socket_info) == 120, "XNet socket information");
_Static_assert(sizeof(struct xnet_datagram) == 56, "XNet datagram information");
_Static_assert(sizeof(struct xnet_wait_item) == 32, "XNet wait item");
_Static_assert(sizeof(struct xnet_resolve) == 56, "XNet resolver descriptor");
_Static_assert(sizeof(struct xnet_interface_info) == 88, "XNet interface information");

#endif
