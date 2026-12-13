/* kernel/net/core/neighbour.h — ARP neighbour cache with pending-packet queues and timer-driven retries (see docs/drivers/network.md, "Neighbour cache"). */
#pragma once
#include "net.h"
#include "network_interface.h"

/* Takes an IPv4 datagram with ETHERNET_HEADER_LENGTH bytes of headroom and sends it to next_hop, resolving its MAC first. */
void neighbour_output(network_interface_t *interface, ip4_t next_hop, network_packet_t *packet);
void neighbour_arp_receive(network_interface_t *interface, const uint8_t *frame, uint32_t length);
/* Gratuitous ARP after an address change. */
void neighbour_announce(network_interface_t *interface);
/* Forgets every entry of the interface (link down, address removed). */
void neighbour_flush_interface(network_interface_t *interface);
/* Boot check that every NIC transmits and receives: ARP probes for the QEMU user-network gateway. */
