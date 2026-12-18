/* kernel/net/ipv6/icmpv6/ndp.h — Neighbor Discovery (RFC 4861) messages, duplicate address probes (RFC 4862) and the MLDv2 minimum (RFC 3810) (see docs/kernel/network-stack.md, "IPv6"). */
#pragma once
#include "net/ipv6/ipv6.h"

/* Router and neighbour solicitations and advertisements, redirects and MLD queries. */
void ndp_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length);
/* Asks for target's link-layer address: to its solicited-node group, or unicast to unicast_mac (NULL = multicast). */
void ndp_send_neighbour_solicitation(network_interface_t *interface, const ip6_t *target, const uint8_t *unicast_mac);
/* Duplicate address detection: a solicitation for the tentative address from :: (RFC 4862 5.4.2). */
void ndp_send_duplicate_probe(network_interface_t *interface, const ip6_t *tentative);
void ndp_send_router_solicitation(network_interface_t *interface);
/* An MLDv2 report of every group the interface listens to; answer = reply to a query (current state, not a change). */
void mld_send_report(network_interface_t *interface, int answer);
