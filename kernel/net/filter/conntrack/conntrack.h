/* kernel/net/filter/conntrack/conntrack.h — connection tracking for the packet filter (see docs/kernel/network-stack.md, "Packet filter"). */
#pragma once
#include "net/core/net.h"

/* nftables ct state bits (linux/netfilter/nf_conntrack_common.h). */
#define CONNTRACK_STATE_INVALID     0x01
#define CONNTRACK_STATE_ESTABLISHED 0x02
#define CONNTRACK_STATE_RELATED     0x04
#define CONNTRACK_STATE_NEW         0x08
#define CONNTRACK_STATE_UNTRACKED   0x40

/* One IP datagram as the filter sees it at a hook. */
typedef struct {
    struct network_interface *interface;   // receiving or sending interface
    ip6_t          source, destination;    // IPv4 mapped
    uint8_t        protocol;
    const uint8_t *payload;                // transport header onward; NULL for a fragment after the first
    uint32_t       length;
} firewall_packet_t;

/* The 5-tuple; ICMP echo uses the identifier as both ports. Packed so that it hashes without padding. */
typedef struct __attribute__((packed)) {
    ip6_t    source, destination;
    uint16_t source_port, destination_port;
    uint8_t  protocol;
} conntrack_tuple_t;

typedef struct conntrack_entry conntrack_entry_t;

/* A packet classified for tracking: its tuple (for an ICMP error, the quoted datagram's) and what it may do. */
typedef struct {
    conntrack_tuple_t  tuple;
    uint8_t            tcp_flags;
    uint8_t            kind;        // CONNTRACK_KIND_*
    conntrack_entry_t *entry;       // found by conntrack_lookup
    int                reply;       // the packet travels in the entry's reply direction
} conntrack_packet_t;

#define CONNTRACK_KIND_TRACKED   0   // TCP, UDP, ICMP echo request, other protocols: may start an entry
#define CONNTRACK_KIND_ANSWER    1   // ICMP echo reply: only matches an entry
#define CONNTRACK_KIND_ERROR     2   // ICMP error: related to the quoted datagram's entry
#define CONNTRACK_KIND_UNTRACKED 3   // neighbour discovery, MLD and other ICMP information messages

/* Parses the packet and finds its entry; returns one CONNTRACK_STATE_* bit. */
uint32_t conntrack_lookup(const firewall_packet_t *packet, conntrack_packet_t *tracked);
/* An accepted packet: updates its entry or creates one for a new connection (dropped when the table is full). */
void conntrack_confirm(conntrack_packet_t *tracked);
