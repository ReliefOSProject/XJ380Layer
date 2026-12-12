// SPDX-License-Identifier: Apache-2.0
#include "../src/xnet_abi.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

int64_t xapi_NetParseAddress(const char *, struct xnet_address *);
int64_t xapi_NetFormatAddress(const struct xnet_address *, char *, uint32_t);
int64_t xapi_NetOpen(const struct xnet_open *, uint64_t *);
int64_t xapi_NetGetCapabilities(struct xnet_capabilities *);
int64_t xapi_NetQuery(uint64_t, struct xnet_socket_info *);
int64_t xapi_NetClose(uint64_t);
int64_t xapi_NetWifiScan(void);

static int check_xnet(void)
{
    struct xnet_address ip;
    char text[64];
    if (xapi_NetParseAddress("fe80::1%3", &ip) || ip.family != XNET_IPV6 || ip.scope != 3 ||
        ip.bytes[0] != 0xfe || ip.bytes[15] != 1 ||
        xapi_NetFormatAddress(&ip, text, 2) != -ENOSPC ||
        xapi_NetFormatAddress(&ip, text, sizeof(text)) || strcmp(text, "fe80::1%3") ||
        xapi_NetParseAddress("127.0.0.1%3", &ip) != -EINVAL)
        return 1;
    struct xnet_capabilities caps = {.header = {sizeof(caps), 1}};
    struct xnet_open desc = {.header = {sizeof(desc), 1}, .family = XNET_IPV4, .transport = XNET_UDP};
    struct xnet_socket_info info = {.header = {sizeof(info), 1}};
    uint64_t handle = 0;
    if (xapi_NetGetCapabilities(&caps) || !caps.present || !caps.dns_results || caps.interfaces != 1 ||
        xapi_NetOpen(&desc, &handle) || !handle || xapi_NetQuery(handle, &info) ||
        info.state != XNET_CREATED || info.transport != XNET_UDP ||
        xapi_NetClose(handle) || xapi_NetWifiScan() != -EOPNOTSUPP)
        return 2;
    return 0;
}

void _start(void)
{
    _exit(check_xnet());
}
