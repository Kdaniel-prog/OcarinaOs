/* kernel/net/ip/route.c — IPv4 routing table and the path MTU cache of both IP versions (see docs/drivers/network.md, "Routing"). */
#include "route.h"
#include "compatibility/linux/linux_uapi.h"

#define PATH_MTU_CACHE_SIZE       16
#define PATH_MTU_LIFETIME         (10 * 60 * 1000)
#define PATH_MTU_MINIMUM          552
#define PATH_MTU_MINIMUM_IPV6     1280

typedef struct {
    ip6_t    destination;
    uint32_t mtu;
    uint64_t expires;
} path_mtu_entry_t;

static route_t routes[ROUTE_MAXIMUM];
static int routes_used;
static path_mtu_entry_t path_mtu_cache[PATH_MTU_CACHE_SIZE];

static int interface_usable(const network_interface_t *interface) {
    return interface && network_interface_is_running(interface);
}

/* Linear scan: the table holds a handful of routes. */
static const route_t *longest_match(ip4_t destination) {
    const route_t *best = NULL;
    for (int position = 0; position < routes_used; position++) {
        const route_t *route = &routes[position];
        if ((destination & ip4_prefix_mask(route->prefix_length)) != route->destination) continue;
        if (!interface_usable(network_interface_find(route->interface_index))) continue;
        if (!best || route->prefix_length > best->prefix_length ||
            (route->prefix_length == best->prefix_length && route->metric < best->metric)) best = route;
    }
    return best;
}

int route_lookup(ip4_t destination, route_result_t *result) {
    network_interface_t *loopback = network_interface_loopback();
    network_interface_t *owner = network_interface_find_by_address(destination);
    if (ip4_is_loopback(destination) || owner) {
        result->interface = loopback;
        result->next_hop = destination;
        result->source = owner ? destination : IP4_LOOPBACK;
        return 0;
    }
    const route_t *route = longest_match(destination == IP4_BROADCAST ? IP4_ANY : destination);
    if (!route) return -ENETUNREACH;
    result->interface = network_interface_find(route->interface_index);
    result->next_hop = destination == IP4_BROADCAST || !route->gateway ? destination : route->gateway;
    result->source = route->preferred_source ? route->preferred_source
                   : result->interface->has_address ? result->interface->ipv4.address : IP4_ANY;
    return 0;
}

int route_add(const route_t *route) {
    if (route->prefix_length > 32 || !network_interface_find(route->interface_index)) return -EINVAL;
    for (int position = 0; position < routes_used; position++) {
        route_t *existing = &routes[position];
        if (existing->destination == route->destination && existing->prefix_length == route->prefix_length &&
            existing->metric == route->metric) {
            *existing = *route;
            return 0;
        }
    }
    if (routes_used == ROUTE_MAXIMUM) return -ENOBUFS;
    routes[routes_used++] = *route;
    return 0;
}

static void remove_at(int position) {
    routes[position] = routes[--routes_used];
}

const route_t *route_find(ip4_t destination, uint8_t prefix_length, uint32_t metric) {
    for (int position = 0; position < routes_used; position++) {
        const route_t *route = &routes[position];
        if (route->destination == destination && route->prefix_length == prefix_length && route->metric == metric) return route;
    }
    return NULL;
}

int route_remove(const route_t *pattern) {
    for (int position = 0; position < routes_used; position++) {
        route_t *route = &routes[position];
        if (route->destination != pattern->destination || route->prefix_length != pattern->prefix_length) continue;
        if (pattern->metric != UINT32_MAX && route->metric != pattern->metric) continue;
        if (pattern->gateway && route->gateway != pattern->gateway) continue;
        if (pattern->interface_index && route->interface_index != pattern->interface_index) continue;
        remove_at(position);
        return 0;
    }
    return -ESRCH;
}

void route_add_interface_routes(network_interface_t *interface) {
    if (interface->hardware_type == ARPHRD_LOOPBACK || !interface->has_address) return;
    route_t subnet = {
        .destination = interface->ipv4.address & ip4_prefix_mask(interface->ipv4.prefix_length),
        .preferred_source = interface->ipv4.address,
        .prefix_length = interface->ipv4.prefix_length,
        .protocol = RTPROT_KERNEL,
        .scope = RT_SCOPE_LINK,
        .interface_index = interface->index,
    };
    route_add(&subnet);
}

void route_remove_interface_routes(network_interface_t *interface) {
    for (int position = routes_used - 1; position >= 0; position--)
        if (routes[position].interface_index == interface->index) remove_at(position);
}

void route_remove_by_protocol(network_interface_t *interface, uint8_t protocol) {
    for (int position = routes_used - 1; position >= 0; position--)
        if (routes[position].interface_index == interface->index && routes[position].protocol == protocol) remove_at(position);
}

int route_count(void) { return routes_used; }
const route_t *route_at(int position) { return position < routes_used ? &routes[position] : NULL; }

uint32_t route_path_mtu(const ip6_t *destination, const network_interface_t *interface) {
    uint32_t mtu = interface->mtu;
    uint64_t now = network_milliseconds();
    for (int slot = 0; slot < PATH_MTU_CACHE_SIZE; slot++) {
        path_mtu_entry_t *entry = &path_mtu_cache[slot];
        if (ip6_equal(&entry->destination, destination) && entry->expires > now && entry->mtu < mtu) mtu = entry->mtu;
    }
    return mtu;
}

void route_learn_path_mtu(const ip6_t *destination, uint32_t mtu) {
    uint32_t floor = ip6_is_v4_mapped(destination) ? PATH_MTU_MINIMUM : PATH_MTU_MINIMUM_IPV6;
    if (mtu < floor) mtu = floor;
    uint64_t now = network_milliseconds();
    path_mtu_entry_t *slot = &path_mtu_cache[0];
    for (int position = 0; position < PATH_MTU_CACHE_SIZE; position++) {
        path_mtu_entry_t *entry = &path_mtu_cache[position];
        if (ip6_equal(&entry->destination, destination)) { slot = entry; break; }
        if (entry->expires < slot->expires) slot = entry;
    }
    slot->destination = *destination;
    slot->mtu = mtu;
    slot->expires = now + PATH_MTU_LIFETIME;
}
