/* kernel/net/core/net.h — network stack types, byte order, checksums and packet buffers (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>

static inline uint16_t htons(uint16_t value) { return (uint16_t)(((value & 0xFF) << 8) | (value >> 8)); }
static inline uint16_t ntohs(uint16_t value) { return htons(value); }
static inline uint32_t htonl(uint32_t value) {
    return (value >> 24) | ((value >> 8) & 0xFF00) | ((value & 0xFF00) << 8) | (value << 24);
}
static inline uint32_t ntohl(uint32_t value) { return htonl(value); }

typedef uint32_t ip4_t;   /* network byte order */

#define IP4(a, b, c, d) htonl(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (d))
#define IP4_ANY        0u
#define IP4_BROADCAST  0xFFFFFFFFu
#define IP4_LOOPBACK   IP4(127, 0, 0, 1)

/* An IPv6 address, or an IPv4 address mapped into ::ffff:0:0/96 (RFC 4291 2.5.5.2); network byte order. */
typedef union { uint8_t bytes[16]; uint16_t halves[8]; uint32_t words[4]; uint64_t quads[2]; } ip6_t;

static inline int ip4_is_loopback(ip4_t address)  { return (ntohl(address) >> 24) == 127; }
static inline int ip4_is_multicast(ip4_t address) { return (ntohl(address) >> 28) == 0xE; }
static inline ip4_t ip4_prefix_mask(uint8_t prefix_length) {
    return prefix_length ? htonl(0xFFFFFFFFu << (32 - prefix_length)) : 0;
}

#define ETHERNET_TYPE_IP4   0x0800
#define ETHERNET_TYPE_ARP   0x0806
#define ETHERNET_TYPE_IP6   0x86DD
#define ETHERNET_HEADER_LENGTH 14
#define MAC_ADDRESS_LENGTH  6

typedef struct __attribute__((packed)) {
    uint8_t  destination[MAC_ADDRESS_LENGTH];
    uint8_t  source[MAC_ADDRESS_LENGTH];
    uint16_t type;
} ethernet_header_t;

#define IP_PROTOCOL_ICMP  1
#define IP_PROTOCOL_TCP   6
#define IP_PROTOCOL_UDP   17
#define IP_PROTOCOL_ICMPV6 58

static inline int ip6_equal(const ip6_t *first, const ip6_t *second) {
    return first->quads[0] == second->quads[0] && first->quads[1] == second->quads[1];
}
static inline ip6_t ip6_unspecified(void) { return (ip6_t){ .quads = { 0, 0 } }; }
static inline ip6_t ip6_loopback(void) { return (ip6_t){ .bytes = { [15] = 1 } }; }
static inline int ip6_is_unspecified(const ip6_t *address) { return !address->quads[0] && !address->quads[1]; }
static inline int ip6_is_v4_mapped(const ip6_t *address) {
    return !address->quads[0] && address->words[2] == htonl(0xFFFF);
}
static inline ip6_t ip6_from_ip4(ip4_t address) { return (ip6_t){ .words = { 0, 0, htonl(0xFFFF), address } }; }
static inline ip4_t ip6_to_ip4(const ip6_t *address) { return address->words[3]; }
/* The wildcard: :: or the mapped IPv4 0.0.0.0. */
static inline int ip6_is_any(const ip6_t *address) {
    return ip6_is_unspecified(address) || (ip6_is_v4_mapped(address) && !address->words[3]);
}
static inline int ip6_is_loopback(const ip6_t *address) { return !address->quads[0] && address->words[2] == 0 && address->words[3] == htonl(1); }
static inline int ip6_is_multicast(const ip6_t *address) { return address->bytes[0] == 0xFF; }
static inline int ip6_is_link_local(const ip6_t *address) { return address->bytes[0] == 0xFE && (address->bytes[1] & 0xC0) == 0x80; }
/* The first prefix_length bits of both addresses are equal. */
static inline int ip6_prefix_equal(const ip6_t *first, const ip6_t *second, uint8_t prefix_length) {
    uint32_t whole_bytes = prefix_length / 8, bits = prefix_length % 8;
    for (uint32_t index = 0; index < whole_bytes; index++) if (first->bytes[index] != second->bytes[index]) return 0;
    return !bits || !((first->bytes[whole_bytes] ^ second->bytes[whole_bytes]) & (0xFF00 >> bits));
}

/* Room in front of every transmitted payload for the Ethernet, IP (IPv4 options or an IPv6 fragment header) and TCP headers. */
#define NETWORK_PACKET_HEADROOM 128

/* One frame or datagram; protocols push headers in front of data and receive queues keep the metadata. */
typedef struct network_packet {
    struct network_packet *next;
    uint8_t  *data;
    uint32_t  length;
    uint32_t  capacity;
    union {
        struct {
            ip6_t     source_address;        // IPv4 addresses mapped
            ip6_t     destination_address;
            uint16_t  source_port;
            uint16_t  destination_port;
        };
        struct { uint32_t netlink_sender_port, netlink_group; };
    };
    int32_t   interface_index;
    uint32_t  sequence;          // TCP: sequence number of data[0]
    uint8_t   storage[];
} network_packet_t;

/* NULL when out of memory; data points headroom bytes into the storage, length bytes long. */
network_packet_t *network_packet_allocate(uint32_t headroom, uint32_t length);
void              network_packet_free(network_packet_t *packet);
static inline uint8_t *network_packet_push(network_packet_t *packet, uint32_t bytes) {
    packet->data -= bytes;
    packet->length += bytes;
    return packet->data;
}
static inline void network_packet_pull(network_packet_t *packet, uint32_t bytes) {
    packet->data += bytes;
    packet->length -= bytes;
}

/* FIFO of packets with a byte count. */
typedef struct {
    network_packet_t *head;
    network_packet_t *tail;
    uint32_t          count;
    uint32_t          bytes;
} network_packet_queue_t;

void              network_packet_queue_append(network_packet_queue_t *queue, network_packet_t *packet);
network_packet_t *network_packet_queue_take(network_packet_queue_t *queue);
void              network_packet_queue_free_all(network_packet_queue_t *queue);

/* One's-complement sum helpers (RFC 1071): accumulate, then fold and invert. */
uint32_t checksum_accumulate(uint32_t sum, const void *data, uint32_t length);
uint16_t checksum_finish(uint32_t sum);
static inline uint16_t internet_checksum(const void *data, uint32_t length) {
    return checksum_finish(checksum_accumulate(0, data, length));
}
/* The addresses and protocol of one IPv4 datagram (what the TCP/UDP pseudo header covers). */
typedef struct { ip4_t source; ip4_t destination; uint8_t protocol; } ipv4_flow_t;
/* The addresses and protocol of one datagram of either IP version (IPv4 addresses mapped). */
typedef struct { ip6_t source; ip6_t destination; uint8_t protocol; } ip_flow_t;
/* UDP, TCP and ICMPv6 checksum over the IPv4 or IPv6 pseudo-header (RFC 8200 8.1) and the segment. */
uint16_t transport_checksum(const ip_flow_t *flow, const void *segment, uint32_t length);

/* Per-datagram send options of either IP version. */
struct network_interface;
typedef struct {
    uint8_t                   hop_limit;        /* IPv4 TTL or IPv6 hop limit, 0 = default */
    uint8_t                   traffic_class;    /* IPv4 type of service or IPv6 traffic class */
    int                       dont_fragment;
    int                       unspecified_source;  /* IPv6 duplicate address detection and early router solicitations send from :: */
    struct network_interface *interface;        /* send out of this interface (DHCP, SO_BINDTODEVICE), NULL = route */
} ip_send_options_t;

/* Byte copy and fill; defined once in kernel/linux/task.c for the whole kernel. */
void memory_copy(void *destination, const void *source, uint64_t length);
void memory_set(void *destination, uint8_t value, uint64_t length);
static inline int memory_compare(const void *first, const void *second, uint32_t length) {
    const uint8_t *first_bytes = first, *second_bytes = second;
    for (uint32_t index = 0; index < length; index++)
        if (first_bytes[index] != second_bytes[index]) return first_bytes[index] < second_bytes[index] ? -1 : 1;
    return 0;
}
#define NETWORK_CONTAINER(pointer, type, member) ((type *)((char *)(pointer) - __builtin_offsetof(type, member)))

/* Monotonic milliseconds since boot: the unit of every stack timer. */
uint64_t network_milliseconds(void);
/* Unpredictable values: SipHash-2-4 keyed by a boot secret (RFC 6528 initial sequence numbers, DHCP ids, ports). */
uint64_t network_keyed_hash(const void *data, uint32_t length);
uint32_t network_random(void);

/* Stack entry points (net.c). */
void net_init(void);   /* after the NIC drivers registered their interfaces; starts the network thread */
void network_shutdown(void);   /* before a reboot or power-off: DHCP leases are released (RFC 2131 4.4.6) */
/* Interrupt-safe: wakes the network thread (NIC interrupts, queued frames, armed timers). */
void network_request_service(void);
/* A socket became readable, writable or failed: wakes its waiters (queue NULL = no socket); kernel lock held. */
struct linux_wait_queue;
void network_socket_wakeup(struct linux_wait_queue *queue);
