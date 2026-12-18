/* kernel/net/ipv6/icmpv6/icmpv6.c — ICMPv6 (RFC 4443): echo, rate-limited errors, errors to transports, path MTU (RFC 8201) (see docs/kernel/network-stack.md, "IPv6"). */
#include "icmpv6.h"
#include "ndp.h"
#include "net/ip/route.h"
#include "net/udp/udp.h"
#include "net/tcp/tcp.h"
#include "compatibility/linux/linux_uapi.h"

#define ICMPV6_ERROR_QUOTE_MAXIMUM  (IPV6_MINIMUM_MTU - IPV6_HEADER_LENGTH - sizeof(icmpv6_header_t))
#define ERROR_TOKENS_MAXIMUM        10     /* burst of errors */
#define ERROR_TOKEN_INTERVAL        100    /* one more error allowed every 100 ms (RFC 4443 2.4 (f)) */

/* Destination-unreachable codes to errno and fatality, as Linux icmpv6_err_convert does. */
static const struct { uint8_t error; uint8_t fatal; } unreachable_errors[] = {
    { ENETUNREACH, 0 }, { EACCES, 1 }, { EHOSTUNREACH, 0 }, { EHOSTUNREACH, 0 }, { ECONNREFUSED, 1 }, { EACCES, 1 }, { EACCES, 1 },
};

static uint32_t error_tokens = ERROR_TOKENS_MAXIMUM;
static uint64_t error_tokens_refilled;

/* Fills the checksum of the ICMPv6 message in packet and sends it; message->message is not used. */
static int send_packet(network_packet_t *packet, const icmpv6_message_t *message) {
    ip_flow_t flow = { message->source, message->destination, IP_PROTOCOL_ICMPV6 };
    if (ip6_is_unspecified(&flow.source) && !message->unspecified_source) {
        int result = ipv6_route_source(&flow.destination, message->interface, &flow.source, NULL);
        if (result < 0) { network_packet_free(packet); return result; }
    }
    icmpv6_header_t *header = (icmpv6_header_t *)packet->data;
    header->checksum = 0;
    header->checksum = transport_checksum(&flow, packet->data, packet->length);
    ip_send_options_t options = { .hop_limit = message->hop_limit, .interface = message->interface,
                                  .unspecified_source = message->unspecified_source };
    return ipv6_send(packet, &flow, &options);
}

int icmpv6_send(const icmpv6_message_t *message) {
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, message->length);
    if (!packet) return -ENOBUFS;
    memory_copy(packet->data, message->message, message->length);
    return send_packet(packet, message);
}

static int error_allowed(void) {
    uint64_t now = network_milliseconds();
    uint64_t earned = (now - error_tokens_refilled) / ERROR_TOKEN_INTERVAL;
    if (earned) {
        error_tokens = (uint32_t)(error_tokens + earned > ERROR_TOKENS_MAXIMUM ? ERROR_TOKENS_MAXIMUM : error_tokens + earned);
        error_tokens_refilled = now;
    }
    if (!error_tokens) return 0;
    error_tokens--;
    return 1;
}

/* RFC 4443 2.4 (e): never about an error, a multicast datagram (except too big and unknown options), or an unidentifiable source. */
static int error_may_be_sent(const ipv6_receive_information_t *information, uint8_t type, uint8_t code) {
    if (ip6_is_unspecified(&information->source) || ip6_is_multicast(&information->source)) return 0;
    if (information->multicast && type != ICMPV6_PACKET_TOO_BIG && !(type == ICMPV6_PARAMETER_PROBLEM && code == ICMPV6_UNRECOGNIZED_OPTION))
        return 0;
    if (information->protocol == IP_PROTOCOL_ICMPV6 && information->datagram_length > information->protocol_offset &&
        information->header[information->protocol_offset] < ICMPV6_INFORMATIONAL_FIRST) return 0;
    return error_allowed();
}

void icmpv6_send_error(const ipv6_receive_information_t *information, uint8_t type, uint8_t code, uint32_t parameter) {
    if (!error_may_be_sent(information, type, code)) return;
    uint32_t quoted = information->datagram_length < ICMPV6_ERROR_QUOTE_MAXIMUM ? information->datagram_length : ICMPV6_ERROR_QUOTE_MAXIMUM;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, (uint32_t)sizeof(icmpv6_header_t) + quoted);
    if (!packet) return;
    *(icmpv6_header_t *)packet->data = (icmpv6_header_t){ .type = type, .code = code, .data = htonl(parameter) };
    memory_copy(packet->data + sizeof(icmpv6_header_t), information->header, quoted);
    icmpv6_message_t outgoing = {
        .source = !information->multicast && ipv6_address_is_local(&information->destination) ? information->destination : ip6_unspecified(),
        .destination = information->source, .interface = ip6_is_link_local(&information->source) ? information->interface : NULL,
    };
    send_packet(packet, &outgoing);
}

/* An error about one of our datagrams: find the transport endpoint from the quoted header and tell it. */
static void error_receive(const icmpv6_header_t *header, const uint8_t *quote, uint32_t length) {
    uint8_t protocol;
    uint32_t offset;
    if (ipv6_upper_layer(quote, length, &protocol, &offset) < 0 || offset + 4 > length) return;
    const ipv6_header_t *inner = (const ipv6_header_t *)quote;
    const uint16_t *ports = (const uint16_t *)(quote + offset);
    icmp_transport_error_t error = {
        .error = EHOSTUNREACH, .source = inner->source, .destination = inner->destination,
        .source_port = ntohs(ports[0]), .destination_port = ntohs(ports[1]),
    };
    if (header->type == ICMPV6_DESTINATION_UNREACHABLE && header->code < sizeof(unreachable_errors) / sizeof(unreachable_errors[0])) {
        error.error = unreachable_errors[header->code].error;
        error.fatal = unreachable_errors[header->code].fatal;
    } else if (header->type == ICMPV6_PACKET_TOO_BIG) {
        error.error = EMSGSIZE;
        error.path_mtu = ntohl(header->data);
        if (error.path_mtu < IPV6_MINIMUM_MTU) return;   // RFC 8201 4: smaller values are ignored
        route_learn_path_mtu(&error.destination, error.path_mtu);
    } else if (header->type == ICMPV6_PARAMETER_PROBLEM) {
        error.error = EPROTO;
        error.fatal = 1;
    }
    if (protocol == IP_PROTOCOL_UDP) udp_icmp_error(&error);
    else if (protocol == IP_PROTOCOL_TCP) tcp_icmp_error(&error);
}

static void echo_reply(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, length);
    if (!packet) return;
    memory_copy(packet->data, message, length);
    packet->data[0] = ICMPV6_ECHO_REPLY;
    icmpv6_message_t outgoing = {
        .source = information->multicast ? ip6_unspecified() : information->destination, .destination = information->source,
        .interface = ip6_is_link_local(&information->source) ? information->interface : NULL,
    };
    send_packet(packet, &outgoing);
}

void icmpv6_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    ip_flow_t flow = { information->source, information->destination, IP_PROTOCOL_ICMPV6 };
    if (length < sizeof(icmpv6_header_t) || transport_checksum(&flow, message, length) != 0) { ipv6_drops.bad_transport++; return; }
    const icmpv6_header_t *header = (const icmpv6_header_t *)message;
    switch (header->type) {
    case ICMPV6_ECHO_REQUEST:
        echo_reply(information, message, length);
        break;
    case ICMPV6_DESTINATION_UNREACHABLE:
    case ICMPV6_PACKET_TOO_BIG:
    case ICMPV6_TIME_EXCEEDED:
    case ICMPV6_PARAMETER_PROBLEM:
        error_receive(header, message + sizeof(icmpv6_header_t), length - (uint32_t)sizeof(icmpv6_header_t));
        break;
    case ICMPV6_MLD_QUERY:
    case ICMPV6_ROUTER_ADVERTISEMENT:
    case ICMPV6_NEIGHBOUR_SOLICITATION:
    case ICMPV6_NEIGHBOUR_ADVERTISEMENT:
        ndp_receive(information, message, length);
        break;
    default:
        break;
    }
}
