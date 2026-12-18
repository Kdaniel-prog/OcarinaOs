/* kernel/net/ip/route.h — IPv4 routing table (longest prefix match) and path MTU cache (see docs/drivers/network.md, "Routing"). */
#pragma once
#include <stdint.h>
#include "net/core/net.h"
#include "net/core/network_interface.h"

/* Linux rtnetlink values (linux/rtnetlink.h), used as they are in the table and in netlink messages. */
#define RTPROT_KERNEL   2
#define RTPROT_BOOT     3
#define RTPROT_STATIC   4
#define RTPROT_DHCP     16
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK     253
#define RT_SCOPE_HOST     254
#define RT_TABLE_MAIN     254
#define ROUTE_MAXIMUM     32
#define DHCP_ROUTE_METRIC 100

typedef struct {
    ip4_t    destination;
    ip4_t    gateway;           // 0 = directly connected
    ip4_t    preferred_source;  // 0 = none
    uint8_t  prefix_length;
    uint8_t  protocol;
    uint8_t  scope;
    uint32_t metric;
    int      interface_index;
} route_t;

typedef struct {
    network_interface_t *interface;
    ip4_t                next_hop;
    ip4_t                source;
} route_result_t;

/* 0 and result filled, or a negative errno (-ENETUNREACH). */
int  route_lookup(ip4_t destination, route_result_t *result);
/* Adds or replaces the route with the same destination, prefix and metric; 0 or a negative errno. */
int  route_add(const route_t *route);
/* The route with this destination, prefix and metric, NULL if none. */
const route_t *route_find(ip4_t destination, uint8_t prefix_length, uint32_t metric);
/* Removes the first route with the pattern's destination and prefix whose metric (UINT32_MAX = any), gateway and
   interface (0 = any) match; 0 or -ESRCH. */
int  route_remove(const route_t *pattern);
void route_add_interface_routes(network_interface_t *interface);
void route_remove_interface_routes(network_interface_t *interface);
/* Removes every route of the interface with the given protocol (DHCP lease loss). */
void route_remove_by_protocol(network_interface_t *interface, uint8_t protocol);
int  route_count(void);
const route_t *route_at(int position);

/* RFC 1191 and RFC 8201 path MTU of either IP version: the smallest of the interface MTU and a learned value (expires after 10 minutes). */
uint32_t route_path_mtu(const ip6_t *destination, const network_interface_t *interface);
void     route_learn_path_mtu(const ip6_t *destination, uint32_t mtu);
