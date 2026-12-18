/* kernel/net/ipv6/ipv6_route.h — the IPv6 routing table: connected prefixes, routers from advertisements, static routes (see docs/kernel/network-stack.md, "IPv6"). */
#pragma once
#include "net/core/net.h"
#include "net/core/network_interface.h"

#define RTPROT_RA                         9      /* linux/rtnetlink.h: learned from a router advertisement */
#define IPV6_ROUTE_METRIC_ADDRESS_CONFIGURATION 256   /* Linux IP6_RT_PRIO_ADDRCONF: connected prefixes */
#define IPV6_ROUTE_METRIC_USER            1024   /* Linux IP6_RT_PRIO_USER: default routers and routes without a metric */
#define IPV6_ROUTE_MAXIMUM                32     /* bounded: lookups scan the whole table */

typedef struct {
    ip6_t    destination;
    ip6_t    gateway;            // :: = on link
    ip6_t    preferred_source;   // :: = none
    uint8_t  prefix_length;
    uint8_t  protocol;           // RTPROT_*
    uint32_t metric;
    int      interface_index;
    uint64_t expires;            // network_milliseconds() deadline, 0 = never
} ipv6_route_t;

typedef struct {
    network_interface_t *interface;
    ip6_t                next_hop;
} ipv6_route_result_t;

/* Longest prefix, then lowest metric; interface forces the outgoing interface. 0 or -ENETUNREACH. */
int  ipv6_route_lookup(const ip6_t *destination, network_interface_t *interface, ipv6_route_result_t *result);
/* Adds or replaces the route with the same destination, prefix, metric and interface; 0 or a negative errno. */
int  ipv6_route_add(const ipv6_route_t *route);
/* The route with the pattern's destination, prefix, metric and interface, NULL if none. */
const ipv6_route_t *ipv6_route_find(const ipv6_route_t *pattern);
/* Removes the first route with the pattern's destination and prefix whose metric (UINT32_MAX = any), gateway (:: = any)
   and interface (0 = any) match; 0 or -ESRCH. */
int  ipv6_route_remove(const ipv6_route_t *pattern);
/* Removes the interface's routes of one protocol, or all of them with protocol 0. */
void ipv6_route_remove_interface(const network_interface_t *interface, uint8_t protocol);
int  ipv6_route_count(void);
const ipv6_route_t *ipv6_route_at(int position);
