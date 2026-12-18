/* kernel/net/ipv4/icmp/icmp.h — ICMPv4: echo, errors and path MTU discovery (see docs/drivers/network.md, "ICMP"). */
#pragma once
#include "net/ipv4/ipv4.h"

#define ICMP_ECHO_REPLY                         0
#define ICMP_DESTINATION_UNREACHABLE            3
#define ICMP_ECHO_REQUEST                       8
#define ICMP_TIME_EXCEEDED                      11
#define ICMP_PARAMETER_PROBLEM                  12
#define ICMP_NETWORK_UNREACHABLE                0
#define ICMP_PROTOCOL_UNREACHABLE               2
#define ICMP_PORT_UNREACHABLE                   3
#define ICMP_FRAGMENTATION_NEEDED               4
#define ICMP_FRAGMENT_REASSEMBLY_TIME_EXCEEDED  1

typedef struct __attribute__((packed)) {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t identifier;     /* echo; unused or next-hop MTU (high half) in errors */
    uint16_t sequence;       /* echo; next-hop MTU for fragmentation needed */
} icmp_header_t;

/* An error that ICMP or ICMPv6 reports to a transport protocol about one of its datagrams. */
typedef struct {
    int      error;          /* positive errno */
    int      fatal;          /* hard error: aborts a connection being opened */
    uint32_t path_mtu;       /* fragmentation needed or packet too big: the new MTU, else 0 */
    ip6_t    source, destination;   /* IPv4 addresses mapped */
    uint16_t source_port, destination_port;
} icmp_transport_error_t;

void icmp_receive(const ipv4_receive_information_t *information, const uint8_t *message, uint32_t length);
/* Reports an error about a received datagram (RFC 1122 3.2.2 rules decide whether one may be sent). */
void icmp_send_error(const ipv4_receive_information_t *information, uint8_t type, uint8_t code, uint16_t next_hop_mtu);
