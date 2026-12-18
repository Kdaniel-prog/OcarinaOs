/* kernel/net/core/neighbour/neighbour.h — ARP and NDP neighbour cache with pending-packet queues and timer-driven retries (see docs/kernel/network-stack.md). */
#pragma once
#include "net/core/net.h"
#include "net/core/network_interface.h"

/* Take an IP datagram with ETHERNET_HEADER_LENGTH bytes of headroom and send it to next_hop, resolving its MAC first. */
void neighbour_output_ipv4(network_interface_t *interface, ip4_t next_hop, network_packet_t *packet);
void neighbour_output_ipv6(network_interface_t *interface, const ip6_t *next_hop, network_packet_t *packet);
/* What an NDP message says about the link-layer address (RFC 4861 7.2.5 and 7.3.3). */
#define NEIGHBOUR_UPDATE_SOLICITED 0x1   /* a solicited advertisement: the neighbour is reachable */
#define NEIGHBOUR_UPDATE_OVERRIDE  0x2   /* the advertisement overrides a cached address */
#define NEIGHBOUR_UPDATE_CREATE    0x4   /* a solicitation or router message: creates a STALE entry */
void neighbour_ndp_update(network_interface_t *interface, const ip6_t *address, const uint8_t mac_address[MAC_ADDRESS_LENGTH], uint32_t flags);
void neighbour_arp_receive(network_interface_t *interface, const uint8_t *frame, uint32_t length);
/* Gratuitous ARP after an address change. */
void neighbour_announce(network_interface_t *interface);
/* Forgets every entry of the interface (link down, address removed). */
void neighbour_flush_interface(network_interface_t *interface);
