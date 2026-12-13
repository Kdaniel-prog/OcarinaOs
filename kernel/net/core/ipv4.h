/* kernel/net/core/ipv4.h — IPv4 input with validation and reassembly, output with routing and fragmentation (see docs/drivers/network.md, "IPv4"). */
#pragma once
#include "net.h"
#include "network_interface.h"

#define IPV4_HEADER_LENGTH        20
#define IPV4_MAXIMUM_LENGTH       65535
#define IPV4_DEFAULT_TTL          64

typedef struct __attribute__((packed)) {
    uint8_t  version_and_length;
    uint8_t  type_of_service;
    uint16_t total_length;
    uint16_t identification;
    uint16_t fragment;
    uint8_t  time_to_live;
    uint8_t  protocol;
    uint16_t checksum;
    ip4_t    source;
    ip4_t    destination;
} ipv4_header_t;

/* What a protocol learns about a received datagram. */
typedef struct {
    network_interface_t *interface;
    ip4_t                source;
    ip4_t                destination;
    uint8_t              protocol;
    int                  broadcast;        /* sent to a broadcast address */
    const uint8_t       *header;           /* the IPv4 header (for ICMP errors and raw sockets) */
    uint32_t             header_length;
    uint32_t             datagram_length;  /* header + payload */
} ipv4_receive_information_t;

typedef struct {
    uint8_t              time_to_live;     /* 0 = IPV4_DEFAULT_TTL */
    uint8_t              type_of_service;
    int                  dont_fragment;
    network_interface_t *interface;        /* send out of this interface (DHCP, SO_BINDTODEVICE), NULL = route */
} ipv4_send_options_t;

void ipv4_receive(network_interface_t *interface, const uint8_t *datagram, uint32_t length);
/* Takes a payload packet with NETWORK_PACKET_HEADROOM; source 0 = the route's preferred source. 0 or a negative errno. */
int  ipv4_send(network_packet_t *packet, ip4_t source, ip4_t destination, uint8_t protocol, const ipv4_send_options_t *options);
/* The source address and path MTU (mtu may be NULL) a datagram to destination would use; 0 or a negative errno. */
int  ipv4_route_source(ip4_t destination, network_interface_t *interface, ip4_t *source, uint32_t *mtu);
int  ipv4_address_is_local(ip4_t address);
/* 255.255.255.255 or the subnet broadcast address of an interface. */
int  ipv4_address_is_broadcast(ip4_t address);
/* Drops counted by reason, reported by the boot self-test. */
typedef struct {
    uint64_t truncated, bad_header, bad_checksum, not_for_us, reassembly_failed, bad_transport;
} ipv4_drop_counters_t;
extern ipv4_drop_counters_t ipv4_drops;
