/* kernel/net/ip/raw.h — raw IPv4 and IPv6 sockets (SOCK_RAW, used by ping and ping6) (see docs/kernel/network-stack.md, "IPv4, ARP and ICMP"). */
#pragma once
#include "ip.h"

#define RAW_ICMPV6_FILTER_WORDS 8   /* struct icmp6_filter: one bit per ICMPv6 type */

typedef struct raw_socket {
    struct raw_socket      *next;
    uint8_t                 protocol;
    int                     ipv6;                /* AF_INET6: payloads arrive without the IP header */
    int                     header_included;     /* IP_HDRINCL */
    int                     checksum_offset;     /* IPV6_CHECKSUM, -1 = none; ICMPv6 always at 2 */
    ip6_t                   local_address;       /* bind, any = every address */
    ip6_t                   remote_address;      /* connect, any = every peer */
    uint32_t                icmp_filter;         /* ICMP_FILTER: bit n set drops ICMP type n */
    uint32_t                icmpv6_filter[RAW_ICMPV6_FILTER_WORDS];   /* ICMP6_FILTER: bit n set drops ICMPv6 type n */
    uint32_t                receive_buffer_limit;
    network_packet_queue_t  receive_queue;       /* IPv4: whole datagrams, header included; IPv6: payloads */
    struct linux_wait_queue *wait_queue;         /* the owning socket's waiters */
} raw_socket_t;

raw_socket_t *raw_socket_create(uint8_t protocol, int ipv6);
void          raw_socket_destroy(raw_socket_t *socket);
/* Takes the payload packet (with headroom); destination NULL = the connected address. 0 or a negative errno. */
int           raw_socket_send(raw_socket_t *socket, network_packet_t *packet, const ip6_t *destination, const ip_send_options_t *options);
/* Copies a received datagram to every matching raw socket of its IP version; returns how many took it. */
int           raw_receive(const ip_receive_information_t *information, const uint8_t *payload, uint32_t length);
