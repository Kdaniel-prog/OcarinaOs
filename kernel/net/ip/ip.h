/* kernel/net/ip/ip.h — the IP layer as UDP, TCP and raw sockets see it: either version, IPv4 addresses mapped (see docs/kernel/network-stack.md, "Dual stack"). */
#pragma once
#include "net/ipv4/ipv4.h"
#include "net/ipv6/ipv6.h"

/* What a transport learns about a received datagram of either version. */
typedef struct {
    network_interface_t              *interface;
    ip6_t                             source;
    ip6_t                             destination;
    uint8_t                           protocol;
    int                               broadcast;   /* IPv4 broadcast or IPv6 multicast: every match gets it, no error is sent */
    const ipv4_receive_information_t *ipv4;        /* exactly one is set: ICMP errors quote the original datagram */
    const ipv6_receive_information_t *ipv6;
} ip_receive_information_t;

/* Which IP versions a socket receives (ip_socket_versions). */
#define IP_VERSION_4 1
#define IP_VERSION_6 2

/* Takes a payload packet with NETWORK_PACKET_HEADROOM and sends it with IPv4 or IPv6 by the destination; 0 or a negative errno. */
int  ip_send(network_packet_t *packet, const ip_flow_t *flow, const ip_send_options_t *options);
/* The source address and path MTU (mtu may be NULL) a datagram to destination would use; 0 or a negative errno. */
int  ip_route_source(const ip6_t *destination, network_interface_t *interface, ip6_t *source, uint32_t *mtu);
int  ip_address_is_local(const ip6_t *address);
/* An IPv4 broadcast or an IPv6 multicast address. */
int  ip_address_is_broadcast(const ip6_t *address);
/* Bytes of the IP header a datagram to destination carries (TCP MSS). */
uint32_t ip_header_length(const ip6_t *destination);
/* Port unreachable for a datagram no socket wants (ICMP or ICMPv6). */
void ip_send_port_unreachable(const ip_receive_information_t *information);
/* A transport found the datagram malformed (bad checksum or length): counted per IP version. */
void ip_count_bad_transport(const ip_receive_information_t *information);
/* The versions a socket bound to local takes: an IPv6 socket on :: takes IPv4 too unless IPV6_V6ONLY is set. */
int  ip_socket_versions(const ip6_t *local, int ipv6_socket, int v6only);
/* Two bound sockets overlap when they share an IP version and one address is a wildcard or both are equal (Linux inet_bind_conflict). */
int  ip_bind_overlaps(const ip6_t *first, int first_versions, const ip6_t *second, int second_versions);
/* The version a datagram from source is. */
static inline int ip_version_of(const ip6_t *address) { return ip6_is_v4_mapped(address) ? IP_VERSION_4 : IP_VERSION_6; }
/* Dotted quad for mapped IPv4 addresses, RFC 5952 text otherwise; returns the length written. */
uint32_t ip_address_to_text(const ip6_t *address, char *text, uint32_t capacity);
