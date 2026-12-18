/* kernel/net/ipv6/icmpv6/icmpv6.h — ICMPv6 (RFC 4443): echo, errors to and from transports, and the NDP and MLD message types (see docs/kernel/network-stack.md, "IPv6"). */
#pragma once
#include "net/ipv6/ipv6.h"

#define ICMPV6_DESTINATION_UNREACHABLE   1
#define ICMPV6_PACKET_TOO_BIG            2
#define ICMPV6_TIME_EXCEEDED             3
#define ICMPV6_PARAMETER_PROBLEM         4
#define ICMPV6_ECHO_REQUEST              128
#define ICMPV6_ECHO_REPLY                129
#define ICMPV6_MLD_QUERY                 130
#define ICMPV6_ROUTER_SOLICITATION       133
#define ICMPV6_ROUTER_ADVERTISEMENT      134
#define ICMPV6_NEIGHBOUR_SOLICITATION    135
#define ICMPV6_NEIGHBOUR_ADVERTISEMENT   136
#define ICMPV6_REDIRECT                  137
#define ICMPV6_MLDV2_REPORT              143
#define ICMPV6_INFORMATIONAL_FIRST       128   /* types below are errors */
#define ICMPV6_NO_ROUTE                  0
#define ICMPV6_ADDRESS_UNREACHABLE       3
#define ICMPV6_PORT_UNREACHABLE          4
#define ICMPV6_HOP_LIMIT_EXCEEDED        0
#define ICMPV6_REASSEMBLY_TIME_EXCEEDED  1
#define ICMPV6_ERRONEOUS_HEADER          0
#define ICMPV6_UNRECOGNIZED_NEXT_HEADER  1
#define ICMPV6_UNRECOGNIZED_OPTION       2

typedef struct __attribute__((packed)) {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint32_t data;    /* echo: identifier and sequence; packet too big: MTU; parameter problem: pointer */
} icmpv6_header_t;

/* One outgoing ICMPv6 message (header and body, checksum filled in by icmpv6_send). */
typedef struct {
    ip6_t                source;        /* unspecified = selected by RFC 6724 (or :: with unspecified_source) */
    ip6_t                destination;
    network_interface_t *interface;     /* NULL = route */
    uint8_t              hop_limit;     /* 0 = default */
    int                  unspecified_source;
    const uint8_t       *message;
    uint32_t             length;
} icmpv6_message_t;

void icmpv6_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length);
/* 0 or a negative errno. */
int  icmpv6_send(const icmpv6_message_t *message);
/* Reports an error about a received datagram, rate limited, under the RFC 4443 2.4 (e) rules. */
void icmpv6_send_error(const ipv6_receive_information_t *information, uint8_t type, uint8_t code, uint32_t parameter);
