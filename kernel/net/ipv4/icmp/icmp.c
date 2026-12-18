/* kernel/net/ipv4/icmp/icmp.c — ICMPv4 (RFC 792, RFC 1122 3.2.2, RFC 1191): echo reply, errors to and from transports (see docs/drivers/network.md, "ICMP"). */
#include "icmp.h"
#include "net/ip/route.h"
#include "net/udp/udp.h"
#include "net/tcp/tcp.h"
#include "compatibility/linux/linux_uapi.h"

#define ICMP_ERROR_QUOTE_MAXIMUM  (576 - IPV4_HEADER_LENGTH - sizeof(icmp_header_t))

/* Destination-unreachable codes to errno and fatality, as Linux icmp_err_convert does. */
static const struct { uint8_t error; uint8_t fatal; } unreachable_errors[] = {
    { ENETUNREACH, 0 }, { EHOSTUNREACH, 0 }, { ENOPROTOOPT, 1 }, { ECONNREFUSED, 1 }, { EMSGSIZE, 0 }, { EOPNOTSUPP, 0 },
    { ENETUNREACH, 1 }, { EHOSTDOWN, 1 }, { ENONET, 1 }, { ENETUNREACH, 1 }, { EHOSTUNREACH, 1 }, { ENETUNREACH, 0 },
    { EHOSTUNREACH, 0 }, { EHOSTUNREACH, 1 }, { EHOSTUNREACH, 1 }, { EHOSTUNREACH, 1 },
};

/* One outgoing ICMP message; the header checksum is filled in. */
typedef struct {
    ip4_t          source;
    ip4_t          destination;
    icmp_header_t  header;
    const uint8_t *body;
    uint32_t       body_length;
} icmp_message_t;

static void icmp_send(const icmp_message_t *message) {
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, sizeof(icmp_header_t) + message->body_length);
    if (!packet) return;
    icmp_header_t *header = (icmp_header_t *)packet->data;
    *header = message->header;
    header->checksum = 0;
    memory_copy(packet->data + sizeof(icmp_header_t), message->body, message->body_length);
    header->checksum = internet_checksum(packet->data, packet->length);
    ipv4_send(packet, &(ipv4_flow_t){ message->source, message->destination, IP_PROTOCOL_ICMP }, NULL);
}

void icmp_send_error(const ipv4_receive_information_t *information, uint8_t type, uint8_t code, uint16_t next_hop_mtu) {
    const ipv4_header_t *header = (const ipv4_header_t *)information->header;
    if (information->broadcast || ip4_is_multicast(information->destination) || information->source == IP4_ANY) return;
    if (ntohs(header->fragment) & 0x1FFF) return;
    if (information->protocol == IP_PROTOCOL_ICMP) {
        const uint8_t *inner = information->header + information->header_length;
        if (information->datagram_length > information->header_length && *inner != ICMP_ECHO_REQUEST && *inner != ICMP_ECHO_REPLY)
            return;   // never answer an ICMP error with an error
    }
    uint32_t quoted = information->datagram_length < ICMP_ERROR_QUOTE_MAXIMUM ? information->datagram_length : ICMP_ERROR_QUOTE_MAXIMUM;
    ip4_t source = ipv4_address_is_local(information->destination) ? information->destination : IP4_ANY;
    icmp_message_t message = {
        .source = source, .destination = information->source,
        .header = { .type = type, .code = code, .sequence = htons(next_hop_mtu) }, .body = information->header, .body_length = quoted,
    };
    icmp_send(&message);
}

/* An error about one of our datagrams: find the transport endpoint from the quoted header and tell it. */
static void icmp_error_receive(const icmp_header_t *header, const uint8_t *quote, uint32_t length) {
    uint8_t type = header->type, code = header->code;
    uint16_t next_hop_mtu = ntohs(header->sequence);   // RFC 1191 puts the next-hop MTU in the low half of the unused word
    if (length < IPV4_HEADER_LENGTH) return;
    const ipv4_header_t *inner = (const ipv4_header_t *)quote;
    uint32_t inner_header_length = (uint32_t)(inner->version_and_length & 0xF) * 4;
    if (inner_header_length < IPV4_HEADER_LENGTH || length < inner_header_length + 8) return;
    const uint16_t *ports = (const uint16_t *)(quote + inner_header_length);
    icmp_transport_error_t error = {
        .error = EHOSTUNREACH, .source = ip6_from_ip4(inner->source), .destination = ip6_from_ip4(inner->destination),
        .source_port = ntohs(ports[0]), .destination_port = ntohs(ports[1]),
    };
    if (type == ICMP_DESTINATION_UNREACHABLE) {
        if (code < sizeof(unreachable_errors) / sizeof(unreachable_errors[0])) {
            error.error = unreachable_errors[code].error;
            error.fatal = unreachable_errors[code].fatal;
        }
        if (code == ICMP_FRAGMENTATION_NEEDED) {
            // RFC 1191: a router without the MTU field means "use the next lower plateau"; 576 is a safe one.
            error.path_mtu = next_hop_mtu ? next_hop_mtu : 576;
            route_learn_path_mtu(&error.destination, error.path_mtu);
        }
    } else if (type == ICMP_PARAMETER_PROBLEM) {
        error.error = EPROTO;
        error.fatal = 1;
    }
    if (inner->protocol == IP_PROTOCOL_UDP) udp_icmp_error(&error);
    else if (inner->protocol == IP_PROTOCOL_TCP) tcp_icmp_error(&error);
}

void icmp_receive(const ipv4_receive_information_t *information, const uint8_t *message, uint32_t length) {
    if (length < sizeof(icmp_header_t) || internet_checksum(message, length) != 0) { ipv4_drops.bad_transport++; return; }
    const icmp_header_t *header = (const icmp_header_t *)message;
    const uint8_t *body = message + sizeof(icmp_header_t);
    uint32_t body_length = length - sizeof(icmp_header_t);
    switch (header->type) {
    case ICMP_ECHO_REQUEST:
        // Broadcast echo requests are ignored, as with Linux icmp_echo_ignore_broadcasts=1.
        if (!information->broadcast) {
            icmp_message_t reply = {
                .source = information->destination, .destination = information->source,
                .header = { .type = ICMP_ECHO_REPLY, .identifier = header->identifier, .sequence = header->sequence },
                .body = body, .body_length = body_length,
            };
            icmp_send(&reply);
        }
        break;
    case ICMP_DESTINATION_UNREACHABLE:
    case ICMP_TIME_EXCEEDED:
    case ICMP_PARAMETER_PROBLEM:
        icmp_error_receive(header, body, body_length);
        break;
    default:
        break;
    }
}
