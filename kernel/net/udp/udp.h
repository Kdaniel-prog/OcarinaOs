/* kernel/net/udp/udp.h — UDP (RFC 768) endpoints of both IP versions in a port hash table, for sockets and kernel users (see docs/kernel/network-stack.md, "UDP"). */
#pragma once
#include "net/core/net.h"
#include "net/ip/ip.h"
#include "net/ipv4/icmp/icmp.h"

#define UDP_HEADER_LENGTH        8
#define UDP_MAXIMUM_PAYLOAD      (IPV4_MAXIMUM_LENGTH - IPV4_HEADER_LENGTH - UDP_HEADER_LENGTH)
#define UDP_OPTION_BROADCAST     0x1
#define UDP_OPTION_REUSE_ADDRESS 0x2
#define UDP_OPTION_REUSE_PORT    0x4
#define UDP_OPTION_RECEIVE_ERRORS 0x8 /* IP_RECVERR: ICMP errors reach unconnected sockets too */
#define UDP_DEFAULT_RECEIVE_BUFFER 212992
/* Bytes charged per queued datagram on top of its payload, like a Linux skb's truesize overhead. */
#define UDP_DATAGRAM_OVERHEAD    256

typedef struct udp_socket {
    struct udp_socket      *next;
    int                     ipv6;                  /* AF_INET6 socket: mapped IPv4 addresses reach it unless v6only */
    int                     v6only;                /* IPV6_V6ONLY */
    ip6_t                   local_address;         /* IPv4 mapped; a wildcard takes every local address */
    uint16_t                local_port;
    ip6_t                   remote_address;
    uint16_t                remote_port;           /* 0 = not connected */
    int                     bound_interface_index; /* 0 = any interface */
    uint32_t                options;
    uint32_t                receive_buffer_limit;
    uint32_t                receive_buffer_used;
    network_packet_queue_t  receive_queue;         /* payloads; metadata in the packet fields */
    int                     pending_error;         /* positive errno from ICMP, reported once */
    uint64_t                drops;
    struct linux_wait_queue *wait_queue;           /* the owning socket's waiters, NULL for kernel users */
    /* Kernel users (DHCP, DHCPv6) get datagrams here instead of the queue; the callback must not keep the packet. */
    void                  (*kernel_receive)(struct udp_socket *socket, const network_packet_t *packet);
    void                   *kernel_context;
} udp_socket_t;

udp_socket_t *udp_socket_create(int ipv6);
void          udp_socket_destroy(udp_socket_t *socket);
/* port 0 picks an ephemeral port; 0 or a negative errno. */
int           udp_socket_bind(udp_socket_t *socket, const ip6_t *address, uint16_t port);
/* A wildcard address and port 0 disconnect; 0 or a negative errno. */
int           udp_socket_connect(udp_socket_t *socket, const ip6_t *address, uint16_t port);
/* Takes the payload packet, sent to its destination_address and destination_port (port 0 = the connected peer). 0 or a negative errno. */
int           udp_socket_send(udp_socket_t *socket, network_packet_t *packet, const ip_send_options_t *options);
/* The next datagram, or NULL; the caller frees it (or peeks without taking). */
network_packet_t *udp_socket_take(udp_socket_t *socket);

void udp_receive(const ip_receive_information_t *information, const uint8_t *segment, uint32_t length);
void udp_icmp_error(const icmp_transport_error_t *error);
