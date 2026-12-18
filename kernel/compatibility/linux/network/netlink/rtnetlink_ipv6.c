/* kernel/compatibility/linux/network/netlink/rtnetlink_ipv6.c — NETLINK_ROUTE for IPv6: address and route messages and requests (see docs/kernel/linux-abi.md, "Netlink"). */
#include "rtnetlink.h"
#include "compatibility/linux/linux_uapi.h"

#define RTA_CACHEINFO           12
#define HUNDREDTHS_PER_SECOND   100      /* USER_HZ: rta_cacheinfo and ifa_cacheinfo count clock ticks */
/* Linux inet6_rtm_newaddr accepts only these IFA_F_* flags from userspace. */
#define USER_ADDRESS_FLAGS      (IFA_F_NODAD | IFA_F_MANAGETEMPADDR | IFA_F_NOPREFIXROUTE)

struct rta_cacheinfo { uint32_t rta_clntref, rta_lastuse; int32_t rta_expires; uint32_t rta_error, rta_used, rta_id, rta_ts, rta_tsage; };

static uint32_t seconds_left(uint64_t deadline, uint64_t now) {
    if (!deadline) return INFINITY_LIFE_TIME;
    return deadline > now ? (uint32_t)((deadline - now) / 1000) : 0;
}

void rtnetlink_ipv6_address_message(netlink_message_t *message, const network_interface_t *interface, const ipv6_address_t *address,
                                    const struct nlmsghdr *header) {
    struct ifaddrmsg *information = netlink_message_start(message, header, sizeof(struct ifaddrmsg));
    if (!information) return;
    information->ifa_family = AF_INET6;
    information->ifa_prefixlen = address->prefix_length;
    information->ifa_flags = (uint8_t)address->flags;
    information->ifa_scope = address->scope;
    information->ifa_index = (uint32_t)interface->index;
    netlink_attribute_put(message, IFA_ADDRESS, address->address.bytes, sizeof(ip6_t));
    uint64_t now = network_milliseconds();
    struct ifa_cacheinfo cache = {
        (address->flags & IFA_F_DEPRECATED) ? 0 : seconds_left(address->preferred_until, now), seconds_left(address->valid_until, now),
        (uint32_t)(address->created / 10), (uint32_t)(address->updated / 10),   // hundredths of a second since boot
    };
    netlink_attribute_put(message, IFA_CACHEINFO, &cache, sizeof(cache));
    netlink_attribute_put_u32(message, IFA_FLAGS, address->flags);
}

void rtnetlink_ipv6_route_message(netlink_message_t *message, const ipv6_route_t *route, const struct nlmsghdr *header) {
    struct rtmsg *information = netlink_message_start(message, header, sizeof(struct rtmsg));
    if (!information) return;
    information->rtm_family = AF_INET6;
    information->rtm_dst_len = route->prefix_length;
    information->rtm_table = RT_TABLE_MAIN;
    information->rtm_protocol = route->protocol;
    information->rtm_scope = RT_SCOPE_UNIVERSE;
    information->rtm_type = RTN_UNICAST;
    netlink_attribute_put_u32(message, RTA_TABLE, RT_TABLE_MAIN);
    if (route->prefix_length) netlink_attribute_put(message, RTA_DST, route->destination.bytes, sizeof(ip6_t));
    if (!ip6_is_unspecified(&route->preferred_source)) netlink_attribute_put(message, RTA_PREFSRC, route->preferred_source.bytes, sizeof(ip6_t));
    if (!ip6_is_unspecified(&route->gateway)) netlink_attribute_put(message, RTA_GATEWAY, route->gateway.bytes, sizeof(ip6_t));
    netlink_attribute_put_u32(message, RTA_OIF, (uint32_t)route->interface_index);
    netlink_attribute_put_u32(message, RTA_PRIORITY, route->metric);
    uint64_t now = network_milliseconds();
    struct rta_cacheinfo cache = { 0 };
    if (route->expires) cache.rta_expires = route->expires > now ? (int32_t)((route->expires - now) * HUNDREDTHS_PER_SECOND / 1000) : 0;
    netlink_attribute_put(message, RTA_CACHEINFO, &cache, sizeof(cache));
}

/* ── Address requests ────────────────────────────────────────────────── */

/* Linux extract_addr: IFA_LOCAL names the address, IFA_ADDRESS stands in for it when alone. */
static int address_of(const netlink_request_view_t *view, ip6_t *address) {
    ip6_t peer;
    int local = netlink_attribute_copy(view, IFA_LOCAL, address->bytes, sizeof(ip6_t));
    int has_peer = netlink_attribute_copy(view, IFA_ADDRESS, peer.bytes, sizeof(ip6_t));
    if (local < 0 || has_peer < 0 || (!local && !has_peer)) return -EINVAL;
    if (!local) *address = peer;
    else if (has_peer && !ip6_equal(&peer, address)) return -EOPNOTSUPP;   // point-to-point peers
    return 0;
}

static int address_add(network_interface_t *interface, const netlink_request_view_t *view, ipv6_address_request_t *address) {
    const struct ifaddrmsg *message = (const struct ifaddrmsg *)(view->header + 1);
    struct ifa_cacheinfo cache = { INFINITY_LIFE_TIME, INFINITY_LIFE_TIME, 0, 0 };
    uint32_t flags = message->ifa_flags;
    if (netlink_attribute_copy(view, IFA_CACHEINFO, &cache, sizeof(cache)) < 0 || netlink_attribute_copy(view, IFA_FLAGS, &flags, sizeof(flags)) < 0)
        return -EINVAL;
    if (!cache.ifa_valid || cache.ifa_prefered > cache.ifa_valid) return -EINVAL;
    address->flags = flags & USER_ADDRESS_FLAGS;
    address->valid_lifetime = cache.ifa_valid;
    address->preferred_lifetime = cache.ifa_prefered;
    if (!ipv6_address_find(interface, &address->address)) return ipv6_address_add(interface, address);
    uint16_t request_flags = view->header->nlmsg_flags;
    if ((request_flags & NLM_F_EXCL) || !(request_flags & NLM_F_REPLACE)) return -EEXIST;
    return ipv6_address_update(interface, address);
}

int rtnetlink_ipv6_address_request(const struct nlmsghdr *request) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct ifaddrmsg)) return -EINVAL;
    const struct ifaddrmsg *message = (const struct ifaddrmsg *)(request + 1);
    if (message->ifa_prefixlen > 128) return -EINVAL;
    netlink_request_view_t view = { request, sizeof(struct ifaddrmsg) };
    ipv6_address_request_t address = { .prefix_length = message->ifa_prefixlen, .origin = IPV6_ORIGIN_STATIC };
    int result = address_of(&view, &address.address);
    if (result < 0) return result;
    network_interface_t *interface = network_interface_find((int)message->ifa_index);
    if (!interface) return -ENODEV;
    if (request->nlmsg_type == RTM_DELADDR) return ipv6_address_remove(interface, &address.address);
    return address_add(interface, &view, &address);
}

/* ── Route requests ──────────────────────────────────────────────────── */

/* Linux rtm_to_fib6_config: only the main table and unicast routes exist here; host bits of the destination are cleared. */
static int route_request_parse(const struct nlmsghdr *request, ipv6_route_t *pattern) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct rtmsg)) return -EINVAL;
    const struct rtmsg *message = (const struct rtmsg *)(request + 1);
    if (message->rtm_dst_len > 128 || message->rtm_src_len) return -EINVAL;
    netlink_request_view_t view = { request, sizeof(struct rtmsg) };
    uint32_t table = message->rtm_table, interface_index = 0;
    *pattern = (ipv6_route_t){ .prefix_length = message->rtm_dst_len, .protocol = message->rtm_protocol, .metric = UINT32_MAX };
    int results[] = {
        netlink_attribute_copy(&view, RTA_TABLE, &table, sizeof(table)),
        netlink_attribute_copy(&view, RTA_DST, pattern->destination.bytes, sizeof(ip6_t)),
        netlink_attribute_copy(&view, RTA_GATEWAY, pattern->gateway.bytes, sizeof(ip6_t)),
        netlink_attribute_copy(&view, RTA_OIF, &interface_index, sizeof(interface_index)),
        netlink_attribute_copy(&view, RTA_PREFSRC, pattern->preferred_source.bytes, sizeof(ip6_t)),
        netlink_attribute_copy(&view, RTA_PRIORITY, &pattern->metric, sizeof(pattern->metric)),
    };
    for (uint32_t index = 0; index < sizeof(results) / sizeof(results[0]); index++)
        if (results[index] < 0) return -EINVAL;
    pattern->interface_index = (int)interface_index;
    for (int byte = 0; byte < 16; byte++) {
        int bits = pattern->prefix_length - byte * 8;
        if (bits < 8) pattern->destination.bytes[byte] &= bits <= 0 ? 0 : (uint8_t)(0xFF00 >> bits);
    }
    if (table != RT_TABLE_UNSPEC && table != RT_TABLE_MAIN) return -EOPNOTSUPP;
    int unicast = message->rtm_type == RTN_UNICAST || (request->nlmsg_type == RTM_DELROUTE && message->rtm_type == RTN_UNSPEC);
    return unicast ? 0 : -EOPNOTSUPP;
}

/* Linux ip6_route_info_create: the outgoing interface comes from RTA_OIF or from the route to a global gateway. */
static int route_create(const struct nlmsghdr *request, ipv6_route_t *route) {
    if (route->metric == UINT32_MAX || !route->metric) route->metric = IPV6_ROUTE_METRIC_USER;
    network_interface_t *interface = route->interface_index ? network_interface_find(route->interface_index) : NULL;
    if (route->interface_index && !interface) return -ENODEV;
    if (!interface && !ip6_is_unspecified(&route->gateway)) {
        ipv6_route_result_t next_hop;
        if (ip6_is_link_local(&route->gateway) || ipv6_route_lookup(&route->gateway, NULL, &next_hop) < 0) return -ENETUNREACH;
        interface = next_hop.interface;
    }
    if (!interface) return -ENODEV;
    route->interface_index = interface->index;
    if (ipv6_route_find(route) && (!(request->nlmsg_flags & NLM_F_REPLACE) || (request->nlmsg_flags & NLM_F_EXCL))) return -EEXIST;
    return ipv6_route_add(route);
}

int rtnetlink_ipv6_route_request(const struct nlmsghdr *request) {
    ipv6_route_t route;
    int result = route_request_parse(request, &route);
    if (result < 0) return result;
    return request->nlmsg_type == RTM_DELROUTE ? ipv6_route_remove(&route) : route_create(request, &route);
}
