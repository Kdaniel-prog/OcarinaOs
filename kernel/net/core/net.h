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

static inline int ip4_is_loopback(ip4_t address)  { return (ntohl(address) >> 24) == 127; }
static inline int ip4_is_multicast(ip4_t address) { return (ntohl(address) >> 28) == 0xE; }
static inline ip4_t ip4_prefix_mask(uint8_t prefix_length) {
    return prefix_length ? htonl(0xFFFFFFFFu << (32 - prefix_length)) : 0;
}

#define ETHERNET_TYPE_IP4   0x0800
#define ETHERNET_TYPE_ARP   0x0806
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

/* Room in front of every transmitted payload for the Ethernet and IPv4 headers (with options) and TCP header. */
#define NETWORK_PACKET_HEADROOM 128

/* One frame or datagram; protocols push headers in front of data and receive queues keep the metadata. */
typedef struct network_packet {
    struct network_packet *next;
    uint8_t  *data;
    uint32_t  length;
    uint32_t  capacity;
    ip4_t     source_address;
    ip4_t     destination_address;
    uint16_t  source_port;
    uint16_t  destination_port;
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
/* UDP and TCP checksum over the IPv4 pseudo-header and the segment. */
/* The addresses and protocol of one IPv4 datagram (what the TCP/UDP pseudo header covers). */
typedef struct { ip4_t source; ip4_t destination; uint8_t protocol; } ipv4_flow_t;
uint16_t transport_checksum(const ipv4_flow_t *flow, const void *segment, uint32_t length);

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
