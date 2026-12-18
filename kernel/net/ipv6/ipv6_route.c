/* kernel/net/ipv6/ipv6_route.c — IPv6 routes with lazy expiry; local addresses route through lo (see docs/kernel/network-stack.md, "IPv6"). */
#include "ipv6_route.h"
#include "ipv6.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "compatibility/linux/linux_uapi.h"

static ipv6_route_t routes[IPV6_ROUTE_MAXIMUM];
static int routes_used;

static void remove_at(int position) { routes[position] = routes[--routes_used]; }

/* Advertised lifetimes end without a timer: expired routes go whenever the table is read. */
static void remove_expired(void) {
    uint64_t now = network_milliseconds();
    for (int position = routes_used - 1; position >= 0; position--)
        if (routes[position].expires && routes[position].expires <= now) remove_at(position);
}

static int interface_usable(const network_interface_t *interface) {
    return interface && network_interface_is_running(interface);
}

static const ipv6_route_t *longest_match(const ip6_t *destination, const network_interface_t *required) {
    const ipv6_route_t *best = NULL;
    for (int position = 0; position < routes_used; position++) {
        const ipv6_route_t *route = &routes[position];
        if (!ip6_prefix_equal(destination, &route->destination, route->prefix_length)) continue;
        if (required && route->interface_index != required->index) continue;
        if (!interface_usable(network_interface_find(route->interface_index))) continue;
        if (!best || route->prefix_length > best->prefix_length ||
            (route->prefix_length == best->prefix_length && route->metric < best->metric)) best = route;
    }
    return best;
}

/* Multicast without an interface leaves through the first running Ethernet interface with IPv6. */
static network_interface_t *multicast_interface(void) {
    for (int position = 0; position < network_interface_count(); position++) {
        network_interface_t *interface = network_interface_at(position);
        if (interface->hardware_type != ARPHRD_LOOPBACK && interface->ipv6 && network_interface_is_running(interface)) return interface;
    }
    return NULL;
}

int ipv6_route_lookup(const ip6_t *destination, network_interface_t *interface, ipv6_route_result_t *result) {
    remove_expired();
    result->next_hop = *destination;
    if (ip6_is_loopback(destination) || ipv6_address_owner(destination)) {
        result->interface = network_interface_loopback();
        return 0;
    }
    if (ip6_is_multicast(destination)) {
        result->interface = interface ? interface : multicast_interface();
        return result->interface ? 0 : -ENETUNREACH;
    }
    const ipv6_route_t *route = longest_match(destination, interface);
    if (!route) {
        // A forced interface reaches link-local destinations without a route (RFC 4007 scope zones).
        if (!interface || !ip6_is_link_local(destination)) return -ENETUNREACH;
        result->interface = interface;
        return 0;
    }
    result->interface = network_interface_find(route->interface_index);
    if (!ip6_is_unspecified(&route->gateway)) result->next_hop = route->gateway;
    return 0;
}

static int same_key(const ipv6_route_t *first, const ipv6_route_t *second) {
    return ip6_equal(&first->destination, &second->destination) && first->prefix_length == second->prefix_length &&
           first->metric == second->metric && first->interface_index == second->interface_index;
}

const ipv6_route_t *ipv6_route_find(const ipv6_route_t *pattern) {
    remove_expired();
    for (int position = 0; position < routes_used; position++)
        if (same_key(&routes[position], pattern)) return &routes[position];
    return NULL;
}

int ipv6_route_add(const ipv6_route_t *route) {
    if (route->prefix_length > 128 || !network_interface_find(route->interface_index)) return -EINVAL;
    remove_expired();
    for (int position = 0; position < routes_used; position++)
        if (same_key(&routes[position], route)) { routes[position] = *route; return 0; }
    if (routes_used == IPV6_ROUTE_MAXIMUM) return -ENOBUFS;
    routes[routes_used++] = *route;
    return 0;
}

int ipv6_route_remove(const ipv6_route_t *pattern) {
    remove_expired();
    for (int position = 0; position < routes_used; position++) {
        const ipv6_route_t *route = &routes[position];
        if (!ip6_equal(&route->destination, &pattern->destination) || route->prefix_length != pattern->prefix_length) continue;
        if (pattern->metric != UINT32_MAX && route->metric != pattern->metric) continue;
        if (!ip6_is_unspecified(&pattern->gateway) && !ip6_equal(&route->gateway, &pattern->gateway)) continue;
        if (pattern->interface_index && route->interface_index != pattern->interface_index) continue;
        remove_at(position);
        return 0;
    }
    return -ESRCH;
}

void ipv6_route_remove_interface(const network_interface_t *interface, uint8_t protocol) {
    for (int position = routes_used - 1; position >= 0; position--)
        if (routes[position].interface_index == interface->index && (!protocol || routes[position].protocol == protocol)) remove_at(position);
}

int ipv6_route_count(void) { remove_expired(); return routes_used; }
const ipv6_route_t *ipv6_route_at(int position) { return position < routes_used ? &routes[position] : NULL; }
