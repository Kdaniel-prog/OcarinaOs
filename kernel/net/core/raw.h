/* kernel/net/core/raw.h — raw IPv4 sockets (SOCK_RAW, used by ping) (see docs/drivers/network.md, "Raw sockets"). */
#pragma once
#include "ipv4.h"

typedef struct raw_socket {
    struct raw_socket      *next;
    uint8_t                 protocol;
    int                     header_included;     /* IP_HDRINCL */
    ip4_t                   local_address;       /* bind, 0 = any */
    ip4_t                   remote_address;      /* connect, 0 = any */
    uint32_t                icmp_filter;         /* ICMP_FILTER: bit n set drops ICMP type n */
    uint32_t                receive_buffer_limit;
    network_packet_queue_t  receive_queue;       /* whole datagrams, IPv4 header included */
    struct linux_wait_queue *wait_queue;         /* the owning socket's waiters */
} raw_socket_t;

raw_socket_t *raw_socket_create(uint8_t protocol);
void          raw_socket_destroy(raw_socket_t *socket);
/* Takes the payload packet (with headroom); destination 0 = the connected address. 0 or a negative errno. */
int           raw_socket_send(raw_socket_t *socket, network_packet_t *packet, ip4_t destination, const ipv4_send_options_t *options);
/* Copies a received datagram to every matching raw socket; returns how many took it. */
int           raw_receive(const ipv4_receive_information_t *information, const uint8_t *payload, uint32_t length);
