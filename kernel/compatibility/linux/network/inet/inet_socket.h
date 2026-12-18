/* kernel/compatibility/linux/network/inet/inet_socket.h — AF_INET and AF_INET6 socket state shared by the UDP, raw and TCP families (see docs/kernel/linux-abi.md, "Sockets"). */
#pragma once
#include "compatibility/linux/network/socket.h"
#include "net/core/net.h"

/* Linux values (linux/in.h, linux/in6.h, linux/tcp.h, linux/icmp.h, linux/icmpv6.h). */
#define IPPROTO_IP     0
#define IPPROTO_ICMP   1
#define IPPROTO_TCP    6
#define IPPROTO_UDP    17
#define IPPROTO_IPV6   41
#define IPPROTO_ICMPV6 58
#define IPPROTO_RAW    255
#define SOL_IP         0
#define SOL_TCP        6
#define SOL_IPV6       41
#define SOL_ICMPV6     58
#define SOL_RAW        255
#define IP_TOS         1
#define IP_TTL         2
#define IP_HDRINCL     3
#define IP_PKTINFO     8
#define IP_MTU_DISCOVER 10
#define IP_RECVERR     11
#define IP_MTU         14
#define IP_PMTUDISC_DONT 0
#define ICMP_FILTER    1
#define ICMP6_FILTER   1
#define IPV6_CHECKSUM        7
#define IPV6_UNICAST_HOPS    16
#define IPV6_MTU_DISCOVER    23
#define IPV6_MTU             24
#define IPV6_RECVERR         25
#define IPV6_V6ONLY          26
#define IPV6_RECVPKTINFO     49
#define IPV6_PKTINFO         50
#define IPV6_TCLASS          67
#define SOCKET_MINIMUM_BUFFER  2304
#define SOCKET_MAXIMUM_BUFFER  212992   /* net.core.rmem_max and wmem_max */

/* Per-socket IP options that every AF_INET family honours. */
typedef struct {
    uint8_t  time_to_live;            /* 0 = default */
    uint8_t  type_of_service;
    uint8_t  path_mtu_discovery;      /* IP_MTU_DISCOVER, Linux default IP_PMTUDISC_WANT (1) */
    uint8_t  packet_information;      /* IP_PKTINFO */
    uint8_t  receive_errors;          /* IP_RECVERR */
    uint8_t  ipv6;                    /* AF_INET6 socket */
    uint8_t  v6only;                  /* IPV6_V6ONLY, Linux default net.ipv6.bindv6only = 0 */
    uint8_t  hop_limit;               /* IPV6_UNICAST_HOPS, 0 = default */
    uint8_t  traffic_class;           /* IPV6_TCLASS */
    uint8_t  ipv6_packet_information; /* IPV6_RECVPKTINFO */
    uint8_t  bound;                   /* IPV6_V6ONLY can no longer change */
    uint32_t socket_options;          /* SO_REUSEADDR, SO_REUSEPORT, SO_BROADCAST, SO_KEEPALIVE as UDP_OPTION_* style bits */
    int      bound_interface_index;   /* SO_BINDTODEVICE */
    uint32_t receive_buffer;          /* SO_RCVBUF as getsockopt reports it (twice the value set) */
    uint32_t send_buffer;             /* SO_SNDBUF */
} inet_options_t;

#define INET_OPTION_REUSE_ADDRESS 0x1
#define INET_OPTION_REUSE_PORT    0x2
#define INET_OPTION_BROADCAST     0x4
#define INET_OPTION_KEEPALIVE     0x8

/* One end of a conversation as a sockaddr_in or sockaddr_in6 names it; IPv4 addresses mapped. */
typedef struct {
    ip6_t    address;
    uint16_t port;
    uint32_t scope_id;      /* sin6_scope_id: the interface of a link-local address */
    int      unspecified;   /* AF_UNSPEC: connect uses it to disconnect */
} inet_endpoint_t;

void    inet_options_initialize(inet_options_t *options, int ipv6, uint32_t receive_buffer, uint32_t send_buffer);
/* SOL_SOCKET, SOL_IP and SOL_IPV6 options common to all AF_INET and AF_INET6 sockets; -ENOPROTOOPT when the option is not one of them. */
int64_t inet_options_set(inet_options_t *options, const socket_option_t *option);
int64_t inet_options_get(const inet_options_t *options, socket_option_t *option);
/* Parses a sockaddr_in for AF_INET sockets or a sockaddr_in6 for AF_INET6 ones. */
int64_t inet_address_parse(const socket_address_t *address, const inet_options_t *options, inet_endpoint_t *endpoint);
void    inet_address_write(socket_address_t *address, const inet_options_t *options, const inet_endpoint_t *endpoint);
/* The hop limit and traffic class a datagram to destination carries. */
void    inet_send_options(const inet_options_t *options, const ip6_t *destination, ip_send_options_t *send);

int tcp_socket_create(int ipv6, uint32_t status_flags, open_file_t **file);
