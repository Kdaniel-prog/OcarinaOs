/* kernel/net/ipv4/ipv4.c — IPv4 (RFC 791, RFC 1122): validation, local delivery, reassembly (RFC 815), routing and fragmentation (see docs/drivers/network.md, "IPv4"). */
#include "ipv4.h"
#include "net/ipv4/icmp/icmp.h"
#include "net/ip/raw.h"
#include "net/ip/route.h"
#include "net/core/neighbour/neighbour.h"
#include "net/ip/reassembly.h"
#include "net/filter/firewall.h"
#include "net/ip/ip.h"
#include "net/udp/udp.h"
#include "net/tcp/tcp.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define FRAGMENT_MORE              0x2000
#define FRAGMENT_DONT              0x4000
#define FRAGMENT_OFFSET_MASK       0x1FFF

ipv4_drop_counters_t ipv4_drops;
static uint16_t next_identification;

int ipv4_address_is_local(ip4_t address) {
    return ip4_is_loopback(address) || network_interface_find_by_address(address) != NULL;
}

int ipv4_address_is_broadcast(ip4_t address) {
    if (address == IP4_BROADCAST) return 1;
    for (int position = 0; position < network_interface_count(); position++) {
        const network_interface_t *interface = network_interface_at(position);
        if (interface->has_address && interface->ipv4.broadcast == address) return 1;
    }
    return 0;
}

/* The transport view of the datagram: addresses mapped into IPv6. */
static ip_receive_information_t transport_information(const ipv4_receive_information_t *information) {
    return (ip_receive_information_t){
        .interface = information->interface, .source = ip6_from_ip4(information->source),
        .destination = ip6_from_ip4(information->destination), .protocol = information->protocol,
        .broadcast = information->broadcast || ip4_is_multicast(information->destination), .ipv4 = information,
    };
}

static int filter_received(firewall_hook_t hook, const ipv4_receive_information_t *information, const uint8_t *payload, uint32_t length) {
    firewall_packet_t packet = { information->interface, ip6_from_ip4(information->source), ip6_from_ip4(information->destination),
                                 information->protocol, payload, length };
    return firewall_filter(hook, &packet) == FIREWALL_ACCEPT;
}

static void deliver(const ipv4_receive_information_t *information, const uint8_t *payload, uint32_t length) {
    if (!filter_received(FIREWALL_LOCAL_IN, information, payload, length)) return;
    ip_receive_information_t transport = transport_information(information);
    switch (information->protocol) {
    case IP_PROTOCOL_ICMP: raw_receive(&transport, payload, length); icmp_receive(information, payload, length); break;
    case IP_PROTOCOL_UDP:  udp_receive(&transport, payload, length); break;
    case IP_PROTOCOL_TCP:  tcp_receive(&transport, payload, length); break;
    default:
        if (!raw_receive(&transport, payload, length) && !information->broadcast)
            icmp_send_error(information, ICMP_DESTINATION_UNREACHABLE, ICMP_PROTOCOL_UNREACHABLE, 0);
    }
}

/* RFC 792: time exceeded (fragment reassembly) when the first fragment had arrived. */
static void reassembly_timed_out(network_interface_t *interface, const uint8_t *first_fragment, uint32_t length) {
    const ipv4_header_t *header = (const ipv4_header_t *)first_fragment;
    uint32_t header_length = (uint32_t)(header->version_and_length & 0xF) * 4;
    ipv4_receive_information_t information = {
        .interface = interface, .source = header->source, .destination = header->destination,
        .protocol = header->protocol, .header = first_fragment, .header_length = header_length,
        .datagram_length = length < header_length + 8 ? length : header_length + 8,
    };
    icmp_send_error(&information, ICMP_TIME_EXCEEDED, ICMP_FRAGMENT_REASSEMBLY_TIME_EXCEEDED, 0);
}

static const reassembly_version_t ipv4_reassembly = { reassembly_timed_out, &ipv4_drops.reassembly_failed };

static int destination_accepted(network_interface_t *interface, ip4_t destination, uint8_t protocol, int *broadcast) {
    *broadcast = 0;
    if (interface->hardware_type == ARPHRD_LOOPBACK) return 1;
    if (destination == IP4_BROADCAST) { *broadcast = 1; return 1; }
    if (!interface->has_address) return protocol == IP_PROTOCOL_UDP;   // a DHCP offer before the address is set
    if (interface->ipv4.broadcast && destination == interface->ipv4.broadcast) { *broadcast = 1; return 1; }
    return destination == interface->ipv4.address || network_interface_find_by_address(destination) != NULL;
}

void ipv4_receive(network_interface_t *interface, const uint8_t *datagram, uint32_t length) {
    if (length < IPV4_HEADER_LENGTH) { ipv4_drops.truncated++; interface->statistics.receive_errors++; return; }
    const ipv4_header_t *header = (const ipv4_header_t *)datagram;
    uint32_t header_length = (uint32_t)(header->version_and_length & 0xF) * 4;
    uint32_t total_length = ntohs(header->total_length);
    if ((header->version_and_length >> 4) != 4 || header_length < IPV4_HEADER_LENGTH || total_length < header_length) {
        ipv4_drops.bad_header++; interface->statistics.receive_errors++; return;
    }
    if (total_length > length || header_length > length) { ipv4_drops.truncated++; interface->statistics.receive_errors++; return; }
    if (interface->hardware_type != ARPHRD_LOOPBACK && internet_checksum(datagram, header_length) != 0) {
        ipv4_drops.bad_checksum++; interface->statistics.receive_errors++; return;
    }
    if (header->source == IP4_BROADCAST || ip4_is_multicast(header->source) ||
        (ip4_is_loopback(header->source) && interface->hardware_type != ARPHRD_LOOPBACK)) {
        ipv4_drops.bad_header++; return;
    }
    ipv4_receive_information_t information = {
        .interface = interface, .source = header->source, .destination = header->destination, .protocol = header->protocol,
        .header = datagram, .header_length = header_length, .datagram_length = total_length,
    };
    const uint8_t *payload = datagram + header_length;
    uint32_t payload_length = total_length - header_length;
    uint16_t fragment = ntohs(header->fragment);
    const uint8_t *transport = fragment & FRAGMENT_OFFSET_MASK ? NULL : payload;
    if (!filter_received(FIREWALL_INGRESS, &information, transport, payload_length)) return;
    if (!destination_accepted(interface, header->destination, header->protocol, &information.broadcast)) {
        filter_received(FIREWALL_FORWARD, &information, transport, payload_length);   // a host does not route: the chain only counts
        ipv4_drops.not_for_us++; return;
    }
    if (!(fragment & (FRAGMENT_MORE | FRAGMENT_OFFSET_MASK))) { deliver(&information, payload, payload_length); return; }
    uint32_t offset = (uint32_t)(fragment & FRAGMENT_OFFSET_MASK) * 8;
    int more = (fragment & FRAGMENT_MORE) != 0;
    if ((more && (payload_length == 0 || payload_length % 8)) || offset + payload_length > IPV4_MAXIMUM_LENGTH - header_length) {
        ipv4_drops.reassembly_failed++; return;
    }
    reassembly_key_t key = { ip6_from_ip4(header->source), ip6_from_ip4(header->destination), header->identification, header->protocol };
    reassembly_queue_t *queue = reassembly_queue_find(&key, interface, &ipv4_reassembly);
    if (!queue) { ipv4_drops.reassembly_failed++; return; }
    reassembly_fragment_t incoming = { datagram, header_length, payload, payload_length, offset, more };
    network_packet_t *whole = reassembly_insert(queue, &incoming);
    if (!whole) return;
    uint8_t first_header[60];
    uint32_t saved_length;
    memory_copy(first_header, reassembly_first_fragment(queue, &saved_length), header_length);
    reassembly_queue_free(queue);
    information.header = first_header;
    information.datagram_length = header_length + whole->length;
    deliver(&information, whole->data, whole->length);
    network_packet_free(whole);
}

static uint32_t path_mtu(ip4_t destination, const network_interface_t *interface) {
    ip6_t mapped = ip6_from_ip4(destination);
    return route_path_mtu(&mapped, interface);
}

int ipv4_route_source(ip4_t destination, network_interface_t *interface, ip4_t *source, uint32_t *mtu) {
    route_result_t route;
    if (interface) {
        route.interface = interface;
        route.source = interface->has_address ? interface->ipv4.address : IP4_ANY;
    } else {
        int result = route_lookup(destination, &route);
        if (result < 0) return result;
    }
    *source = route.source;
    if (mtu) *mtu = path_mtu(destination, route.interface);
    return 0;
}

/* Prepends the template header with this datagram's length and fragment field. */
static void push_header(network_packet_t *packet, const ipv4_header_t *template, uint16_t fragment) {
    ipv4_header_t *header = (ipv4_header_t *)network_packet_push(packet, IPV4_HEADER_LENGTH);
    *header = *template;
    header->total_length = htons((uint16_t)packet->length);
    header->fragment = htons(fragment);
    header->checksum = internet_checksum(header, IPV4_HEADER_LENGTH);
}

static int filter_sent(network_interface_t *interface, const ipv4_header_t *template, const network_packet_t *packet) {
    firewall_packet_t filtered = { interface, ip6_from_ip4(template->source), ip6_from_ip4(template->destination), template->protocol,
                                   packet->data, packet->length };
    return firewall_filter(FIREWALL_LOCAL_OUT, &filtered) == FIREWALL_ACCEPT;
}

int ipv4_send(network_packet_t *packet, const ipv4_flow_t *flow, const ip_send_options_t *options) {
    ip4_t destination = flow->destination;
    route_result_t route;
    if (options && options->interface) {
        // A forced interface still uses its gateway for destinations that are not on the link.
        route_result_t routed;
        route.interface = options->interface;
        route.next_hop = destination;
        route.source = options->interface->has_address ? options->interface->ipv4.address : IP4_ANY;
        if (destination != IP4_BROADCAST && route_lookup(destination, &routed) == 0 && routed.interface == route.interface)
            route.next_hop = routed.next_hop;
    } else if (route_lookup(destination, &route) < 0) {
        network_packet_free(packet);
        return -ENETUNREACH;
    }
    if (!network_interface_is_running(route.interface)) { network_packet_free(packet); return -ENETDOWN; }
    ipv4_header_t template = {
        .version_and_length = 0x45, .type_of_service = options ? options->traffic_class : 0,
        .identification = htons(next_identification++),
        .time_to_live = options && options->hop_limit ? options->hop_limit : IPV4_DEFAULT_TTL,
        .protocol = flow->protocol, .source = flow->source ? flow->source : route.source, .destination = destination,
    };
    if (!filter_sent(route.interface, &template, packet)) { network_packet_free(packet); return -EPERM; }   // NF_DROP on output
    uint32_t mtu = path_mtu(destination, route.interface);
    int dont_fragment = options && options->dont_fragment;
    if (packet->length + IPV4_HEADER_LENGTH <= mtu) {
        push_header(packet, &template, dont_fragment ? FRAGMENT_DONT : 0);
        neighbour_output_ipv4(route.interface, route.next_hop, packet);
        return 0;
    }
    if (dont_fragment || packet->length + IPV4_HEADER_LENGTH > IPV4_MAXIMUM_LENGTH) { network_packet_free(packet); return -EMSGSIZE; }
    uint32_t piece_size = (mtu - IPV4_HEADER_LENGTH) & ~7u;
    for (uint32_t offset = 0; offset < packet->length; offset += piece_size) {
        uint32_t piece = packet->length - offset < piece_size ? packet->length - offset : piece_size;
        network_packet_t *fragment = network_packet_allocate(ETHERNET_HEADER_LENGTH + IPV4_HEADER_LENGTH, piece);
        if (!fragment) break;
        memory_copy(fragment->data, packet->data + offset, piece);
        uint16_t flags = (uint16_t)((offset / 8) | (offset + piece < packet->length ? FRAGMENT_MORE : 0));
        push_header(fragment, &template, flags);
        neighbour_output_ipv4(route.interface, route.next_hop, fragment);
    }
    network_packet_free(packet);
    return 0;
}
