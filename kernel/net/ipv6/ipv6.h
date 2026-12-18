/* kernel/net/ipv6/ipv6.h — IPv6 (RFC 8200): input with extension headers and reassembly, output with fragmentation (see docs/kernel/network-stack.md, "IPv6"). */
#pragma once
#include "net/core/net.h"
#include "net/core/network_interface.h"

#define IPV6_HEADER_LENGTH           40
#define IPV6_FRAGMENT_HEADER_LENGTH  8
#define IPV6_MINIMUM_MTU             1280
#define IPV6_DEFAULT_HOP_LIMIT       64
#define IPV6_MAXIMUM_PAYLOAD         65535

/* Extension header and upper-layer protocol numbers (RFC 8200 4, IANA). */
#define IPV6_NEXT_HOP_BY_HOP     0
#define IPV6_NEXT_ROUTING        43
#define IPV6_NEXT_FRAGMENT       44
#define IPV6_NEXT_NONE           59
#define IPV6_NEXT_DESTINATION    60

typedef struct __attribute__((packed)) {
    uint32_t version_class_flow;   // version 4 bits, traffic class 8, flow label 20
    uint16_t payload_length;
    uint8_t  next_header;
    uint8_t  hop_limit;
    ip6_t    source;
    ip6_t    destination;
} ipv6_header_t;

/* What a protocol learns about a received IPv6 datagram. */
typedef struct {
    network_interface_t *interface;
    ip6_t                source;
    ip6_t                destination;
    uint8_t              protocol;          /* the upper-layer header after the extension headers */
    uint8_t              hop_limit;
    int                  multicast;
    const uint8_t       *header;            /* the IPv6 header: ICMPv6 errors quote from here */
    uint32_t             datagram_length;   /* bytes available from header on */
    uint32_t             protocol_offset;   /* where the upper-layer header starts, from header */
} ipv6_receive_information_t;

void ipv6_receive(network_interface_t *interface, const uint8_t *datagram, uint32_t length);
/* Takes a payload packet with NETWORK_PACKET_HEADROOM; an unspecified source is chosen by RFC 6724. 0 or a negative errno. */
int  ipv6_send(network_packet_t *packet, const ip_flow_t *flow, const ip_send_options_t *options);
/* The RFC 6724 source address and path MTU (mtu may be NULL) a datagram to destination would use; 0 or a negative errno. */
int  ipv6_route_source(const ip6_t *destination, network_interface_t *interface, ip6_t *source, uint32_t *mtu);
/* Skips the extension headers of a (quoted) datagram: the upper-layer protocol and where it starts; 0, or -1 when truncated. */
int  ipv6_upper_layer(const uint8_t *datagram, uint32_t length, uint8_t *protocol, uint32_t *offset);
/* The address is assigned to an interface (and not tentative), or ::1. */
int  ipv6_address_is_local(const ip6_t *address);
/* RFC 5952 text ("fe80::1"); returns the length written (at most 39 characters plus the terminator). */
uint32_t ipv6_address_to_text(const ip6_t *address, char *text, uint32_t capacity);
/* Drops counted by reason, reported by the boot self-test. */
typedef struct {
    uint64_t truncated, bad_header, not_for_us, reassembly_failed, bad_transport;
} ipv6_drop_counters_t;
extern ipv6_drop_counters_t ipv6_drops;
