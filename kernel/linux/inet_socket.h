/* kernel/linux/inet_socket.h — AF_INET socket state shared by the UDP, raw and TCP families (see docs/linux-abi.md, "Sockets"). */
#pragma once
#include "socket.h"
#include "core/net.h"

/* Linux values (linux/in.h, linux/tcp.h, linux/icmp.h). */
#define IPPROTO_IP     0
#define IPPROTO_ICMP   1
#define IPPROTO_TCP    6
#define IPPROTO_UDP    17
#define IPPROTO_RAW    255
#define SOL_IP         0
#define SOL_TCP        6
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
#define SOCKET_MINIMUM_BUFFER  2304
#define SOCKET_MAXIMUM_BUFFER  212992   /* net.core.rmem_max and wmem_max */

/* Per-socket IP options that every AF_INET family honours. */
typedef struct {
    uint8_t  time_to_live;            /* 0 = default */
    uint8_t  type_of_service;
    uint8_t  path_mtu_discovery;      /* IP_MTU_DISCOVER, Linux default IP_PMTUDISC_WANT (1) */
    uint8_t  packet_information;      /* IP_PKTINFO */
    uint8_t  receive_errors;          /* IP_RECVERR */
    uint32_t socket_options;          /* SO_REUSEADDR, SO_REUSEPORT, SO_BROADCAST, SO_KEEPALIVE as UDP_OPTION_* style bits */
    int      bound_interface_index;   /* SO_BINDTODEVICE */
    uint32_t receive_buffer;          /* SO_RCVBUF as getsockopt reports it (twice the value set) */
    uint32_t send_buffer;             /* SO_SNDBUF */
} inet_options_t;

#define INET_OPTION_REUSE_ADDRESS 0x1
#define INET_OPTION_REUSE_PORT    0x2
#define INET_OPTION_BROADCAST     0x4
#define INET_OPTION_KEEPALIVE     0x8

void    inet_options_initialize(inet_options_t *options, uint32_t receive_buffer, uint32_t send_buffer);
/* SOL_SOCKET and SOL_IP options common to all AF_INET sockets; -ENOPROTOOPT when the option is not one of them. */
int64_t inet_options_set(inet_options_t *options, int level, int option, const uint8_t *value, uint32_t length);
int64_t inet_options_get(const inet_options_t *options, int level, int option, uint8_t *value, uint32_t *length);
/* Parses a sockaddr_in; AF_UNSPEC is reported as *unspecified (connect uses it to disconnect). */
int64_t inet_address_parse(const uint8_t *address, uint32_t length, ip4_t *ip, uint16_t *port, int *unspecified);
void    inet_address_write(uint8_t *address, uint32_t *length, ip4_t ip, uint16_t port);
/* Copies a user-visible int option value (Linux accepts any length >= 4, and a single byte for some IP options). */
int64_t inet_option_integer(const uint8_t *value, uint32_t length, int *result);
int64_t inet_option_put_integer(uint8_t *value, uint32_t *length, int integer);

int tcp_socket_create(uint32_t status_flags, open_file_t **file);
