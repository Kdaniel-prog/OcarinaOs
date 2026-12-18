/* kernel/net/ip/reassembly.h — fragment reassembly shared by IPv4 (RFC 815) and IPv6 (RFC 8200 4.5) (see docs/kernel/network-stack.md, "IPv4, ARP and ICMP"). */
#pragma once
#include "net/core/net.h"
#include "net/core/network_interface.h"

#define REASSEMBLY_SAVED_HEADER  128   /* bytes of the first fragment kept for the time-exceeded error */

/* What identifies one datagram being reassembled (RFC 791 and RFC 8200 4.5). */
typedef struct {
    ip6_t    source;
    ip6_t    destination;
    uint32_t identification;
    uint8_t  protocol;       // IPv4 only, 0 for IPv6
} reassembly_key_t;

/* Per IP version: the error a timed-out queue sends (when its first fragment arrived) and where failures are counted. */
typedef struct {
    void     (*timed_out)(network_interface_t *interface, const uint8_t *first_fragment, uint32_t length);
    uint64_t  *failures;
} reassembly_version_t;

/* One received fragment: the headers in front of its payload, and the payload at byte offset in the datagram. */
typedef struct {
    const uint8_t *header;
    uint32_t       header_length;
    const uint8_t *payload;
    uint32_t       length;
    uint32_t       offset;
    int            more;
} reassembly_fragment_t;

typedef struct reassembly_queue reassembly_queue_t;

/* The queue of the datagram, created when new; NULL when the queue limit is reached or memory is out. */
reassembly_queue_t *reassembly_queue_find(const reassembly_key_t *key, network_interface_t *interface, const reassembly_version_t *version);
/* The whole payload once the datagram is complete (the caller frees it and then the queue), NULL otherwise. */
network_packet_t *reassembly_insert(reassembly_queue_t *queue, const reassembly_fragment_t *fragment);
/* The saved start of the first fragment (its headers, then payload bytes). */
const uint8_t *reassembly_first_fragment(const reassembly_queue_t *queue, uint32_t *length);
void reassembly_queue_free(reassembly_queue_t *queue);
