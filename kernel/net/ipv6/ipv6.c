/* kernel/net/ipv6/ipv6.c — IPv6 (RFC 8200): validation, extension headers, reassembly, routing and fragmentation (see docs/kernel/network-stack.md, "IPv6"). */
#include "ipv6.h"
#include "net/ip/ip.h"
#include "net/ipv6/icmpv6/icmpv6.h"
#include "net/ip/raw.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "ipv6_route.h"
#include "net/ip/route.h"
#include "net/core/neighbour/neighbour.h"
#include "net/ip/reassembly.h"
#include "net/filter/firewall.h"
#include "net/udp/udp.h"
#include "net/tcp/tcp.h"
#include "compatibility/linux/linux_uapi.h"

#define FRAGMENT_OFFSET_MASK   0xFFF8
#define FRAGMENT_MORE          0x0001
#define OPTION_PAD1            0
#define OPTION_ACTION_SKIP     0
#define OPTION_ACTION_DISCARD  1
#define OPTION_ACTION_ERROR    2      /* discard and send a parameter problem */
#define OPTION_ACTION_UNICAST_ERROR 3 /* the same, unless the destination was multicast */
#define MULTICAST_HOP_LIMIT    1      /* IPV6_MULTICAST_HOPS default */

ipv6_drop_counters_t ipv6_drops;

/* Where the extension header walk stands: bytes holds the rest of the datagram, base is its offset from the IPv6 header. */
typedef struct {
    const uint8_t *bytes;
    uint32_t       length;
    uint32_t       offset;
    uint32_t       base;
    uint8_t        next_header;
    uint32_t       next_header_offset;   /* where the field naming next_header sits, for parameter problems */
} header_walk_t;

static void walk_datagram(ipv6_receive_information_t *information, header_walk_t *walk);

static uint32_t ipv6_flow_hash(const ip6_t *source, const ip6_t *destination) {
    ip6_t pair[2] = { *source, *destination };
    return (uint32_t)network_keyed_hash(pair, sizeof(pair));
}

int ipv6_address_is_local(const ip6_t *address) {
    return ip6_is_loopback(address) || ipv6_address_owner(address) != NULL;
}

/* ── Input ───────────────────────────────────────────────────────────── */

static int destination_accepted(network_interface_t *interface, const ip6_t *destination, int *multicast) {
    *multicast = ip6_is_multicast(destination);
    if (interface->hardware_type == ARPHRD_LOOPBACK) return 1;
    if (*multicast) return ipv6_interface_listens(interface, destination);
    return ipv6_address_is_local(destination);
}

static void parameter_problem(const ipv6_receive_information_t *information, uint8_t code, uint32_t pointer) {
    icmpv6_send_error(information, ICMPV6_PARAMETER_PROBLEM, code, pointer);
}

/* RFC 8200 4.2: options are TLVs whose two high type bits say what an unknown option means. 1 = continue, 0 = drop. */
static int options_acceptable(const ipv6_receive_information_t *information, const header_walk_t *walk, uint32_t header_length) {
    uint32_t position = walk->offset + 2, end = walk->offset + header_length;
    while (position < end) {
        uint8_t type = walk->bytes[position];
        if (type == OPTION_PAD1) { position++; continue; }
        if (position + 2 > end || position + 2 + walk->bytes[position + 1] > end) {
            parameter_problem(information, ICMPV6_ERRONEOUS_HEADER, walk->base + position);
            return 0;
        }
        uint8_t action = type >> 6;
        // Pad1/PadN and the Router Alert option (5) are known; nothing else is.
        if (type != 1 && type != 5 && action != OPTION_ACTION_SKIP) {
            if (action == OPTION_ACTION_ERROR || (action == OPTION_ACTION_UNICAST_ERROR && !information->multicast))
                parameter_problem(information, ICMPV6_UNRECOGNIZED_OPTION, walk->base + position);
            return 0;
        }
        position += 2u + walk->bytes[position + 1];
    }
    return 1;
}

/* The filter sees ports only when the walk has reached a transport header. */
static int filter_received(firewall_hook_t hook, const ipv6_receive_information_t *information, const header_walk_t *walk) {
    uint8_t next = walk->next_header;
    int transport = next == IP_PROTOCOL_TCP || next == IP_PROTOCOL_UDP || next == IP_PROTOCOL_ICMPV6;
    firewall_packet_t packet = { information->interface, information->source, information->destination, next,
                                 transport ? walk->bytes + walk->offset : NULL, walk->length - walk->offset };
    return firewall_filter(hook, &packet) == FIREWALL_ACCEPT;
}

static void deliver(ipv6_receive_information_t *information, const header_walk_t *walk) {
    const uint8_t *payload = walk->bytes + walk->offset;
    uint32_t length = walk->length - walk->offset;
    if (!filter_received(FIREWALL_LOCAL_IN, information, walk)) return;
    information->protocol = walk->next_header;
    information->protocol_offset = walk->base + walk->offset;
    ip_receive_information_t transport = {
        .interface = information->interface, .source = information->source, .destination = information->destination,
        .protocol = walk->next_header, .broadcast = information->multicast, .ipv6 = information,
    };
    switch (walk->next_header) {
    case IP_PROTOCOL_ICMPV6: raw_receive(&transport, payload, length); icmpv6_receive(information, payload, length); break;
    case IP_PROTOCOL_UDP:    udp_receive(&transport, payload, length); break;
    case IP_PROTOCOL_TCP:    tcp_receive(&transport, payload, length); break;
    default:
        if (!raw_receive(&transport, payload, length))
            parameter_problem(information, ICMPV6_UNRECOGNIZED_NEXT_HEADER, walk->base + walk->next_header_offset);
    }
}

/* RFC 8200 4.5 time exceeded (fragment reassembly) to the source of the first fragment. */
static void reassembly_timed_out(network_interface_t *interface, const uint8_t *first_fragment, uint32_t length) {
    const ipv6_header_t *header = (const ipv6_header_t *)first_fragment;
    ipv6_receive_information_t information = {
        .interface = interface, .source = header->source, .destination = header->destination,
        .header = first_fragment, .datagram_length = length,
    };
    icmpv6_send_error(&information, ICMPV6_TIME_EXCEEDED, ICMPV6_REASSEMBLY_TIME_EXCEEDED, 0);
}

static const reassembly_version_t ipv6_reassembly = { reassembly_timed_out, &ipv6_drops.reassembly_failed };

/* A fragment header: an atomic fragment continues the walk, others wait in a queue until the datagram is whole. */
static void receive_fragment(ipv6_receive_information_t *information, header_walk_t *walk) {
    if (walk->offset + IPV6_FRAGMENT_HEADER_LENGTH > walk->length) { ipv6_drops.truncated++; return; }
    const uint8_t *fragment = walk->bytes + walk->offset;
    uint16_t offset_and_flags = (uint16_t)(fragment[2] << 8 | fragment[3]);
    uint32_t identification;
    memory_copy(&identification, fragment + 4, sizeof(identification));
    uint32_t payload_offset = walk->offset + IPV6_FRAGMENT_HEADER_LENGTH, payload_length = walk->length - payload_offset;
    uint32_t offset = offset_and_flags & FRAGMENT_OFFSET_MASK;
    int more = offset_and_flags & FRAGMENT_MORE;
    walk->next_header = fragment[0];
    walk->next_header_offset = walk->offset;
    if (!offset && !more) { walk->offset = payload_offset; walk_datagram(information, walk); return; }   // RFC 6946
    if (more && (payload_length == 0 || payload_length % 8)) {
        parameter_problem(information, ICMPV6_ERRONEOUS_HEADER, (uint32_t)__builtin_offsetof(ipv6_header_t, payload_length));
        return;
    }
    if (offset + payload_length > IPV6_MAXIMUM_PAYLOAD) {
        parameter_problem(information, ICMPV6_ERRONEOUS_HEADER, walk->base + walk->offset + 2);
        return;
    }
    reassembly_key_t key = { information->source, information->destination, identification, 0 };
    reassembly_queue_t *queue = reassembly_queue_find(&key, information->interface, &ipv6_reassembly);
    if (!queue) { ipv6_drops.reassembly_failed++; return; }
    reassembly_fragment_t incoming = { information->header, walk->base + payload_offset, walk->bytes + payload_offset, payload_length,
                                       offset, more };
    network_packet_t *whole = reassembly_insert(queue, &incoming);
    if (!whole) return;
    uint8_t first_fragment[REASSEMBLY_SAVED_HEADER];
    uint32_t saved_length;
    memory_copy(first_fragment, reassembly_first_fragment(queue, &saved_length), REASSEMBLY_SAVED_HEADER);
    reassembly_queue_free(queue);
    ipv6_receive_information_t reassembled = *information;
    reassembled.header = first_fragment;
    reassembled.datagram_length = saved_length;
    header_walk_t whole_walk = { whole->data, whole->length, 0, walk->base + payload_offset, walk->next_header, walk->next_header_offset };
    walk_datagram(&reassembled, &whole_walk);
    network_packet_free(whole);
}

/* RFC 8200 4.1: hop-by-hop options only first; a routing header with segments left cannot be processed by a host. */
static void walk_datagram(ipv6_receive_information_t *information, header_walk_t *walk) {
    for (;;) {
        uint8_t next = walk->next_header;
        if (next == IPV6_NEXT_FRAGMENT) { receive_fragment(information, walk); return; }
        if (next == IPV6_NEXT_NONE) return;
        if (next != IPV6_NEXT_HOP_BY_HOP && next != IPV6_NEXT_ROUTING && next != IPV6_NEXT_DESTINATION) { deliver(information, walk); return; }
        if (next == IPV6_NEXT_HOP_BY_HOP && walk->base + walk->offset != IPV6_HEADER_LENGTH) {
            parameter_problem(information, ICMPV6_UNRECOGNIZED_NEXT_HEADER, walk->base + walk->next_header_offset);
            return;
        }
        if (walk->offset + 2 > walk->length) { ipv6_drops.truncated++; return; }
        uint32_t header_length = ((uint32_t)walk->bytes[walk->offset + 1] + 1) * 8;
        if (walk->offset + header_length > walk->length) { ipv6_drops.truncated++; return; }
        if (next == IPV6_NEXT_ROUTING && walk->bytes[walk->offset + 3] != 0) {
            parameter_problem(information, ICMPV6_ERRONEOUS_HEADER, walk->base + walk->offset + 2);
            return;
        }
        if (next != IPV6_NEXT_ROUTING && !options_acceptable(information, walk, header_length)) return;
        walk->next_header = walk->bytes[walk->offset];
        walk->next_header_offset = walk->offset;
        walk->offset += header_length;
    }
}

void ipv6_receive(network_interface_t *interface, const uint8_t *datagram, uint32_t length) {
    if (length < IPV6_HEADER_LENGTH) { ipv6_drops.truncated++; interface->statistics.receive_errors++; return; }
    const ipv6_header_t *header = (const ipv6_header_t *)datagram;
    uint32_t payload_length = ntohs(header->payload_length);
    if ((ntohl(header->version_class_flow) >> 28) != 6 || !payload_length) {
        ipv6_drops.bad_header++; interface->statistics.receive_errors++; return;
    }
    if (IPV6_HEADER_LENGTH + payload_length > length) { ipv6_drops.truncated++; interface->statistics.receive_errors++; return; }
    ip6_t source = header->source, destination = header->destination;
    if (ip6_is_multicast(&source) || ip6_is_v4_mapped(&source) || ip6_is_v4_mapped(&destination) ||
        ((ip6_is_loopback(&source) || ip6_is_loopback(&destination)) && interface->hardware_type != ARPHRD_LOOPBACK)) {
        ipv6_drops.bad_header++; return;
    }
    ipv6_receive_information_t information = {
        .interface = interface, .source = source, .destination = destination, .hop_limit = header->hop_limit,
        .header = datagram, .datagram_length = IPV6_HEADER_LENGTH + payload_length,
    };
    header_walk_t walk = { datagram, IPV6_HEADER_LENGTH + payload_length, IPV6_HEADER_LENGTH, 0, header->next_header,
                           (uint32_t)__builtin_offsetof(ipv6_header_t, next_header) };
    if (!filter_received(FIREWALL_INGRESS, &information, &walk)) return;
    if (!destination_accepted(interface, &destination, &information.multicast)) {
        filter_received(FIREWALL_FORWARD, &information, &walk);   // a host does not route: the chain only counts
        ipv6_drops.not_for_us++; return;
    }
    walk_datagram(&information, &walk);
}

int ipv6_upper_layer(const uint8_t *datagram, uint32_t length, uint8_t *protocol, uint32_t *offset) {
    if (length < IPV6_HEADER_LENGTH) return -1;
    uint8_t next = ((const ipv6_header_t *)datagram)->next_header;
    uint32_t position = IPV6_HEADER_LENGTH;
    while (next == IPV6_NEXT_HOP_BY_HOP || next == IPV6_NEXT_ROUTING || next == IPV6_NEXT_DESTINATION || next == IPV6_NEXT_FRAGMENT) {
        if (position + 8 > length) return -1;
        uint32_t header_length = next == IPV6_NEXT_FRAGMENT ? IPV6_FRAGMENT_HEADER_LENGTH : ((uint32_t)datagram[position + 1] + 1) * 8;
        next = datagram[position];
        position += header_length;
    }
    *protocol = next;
    *offset = position;
    return position <= length ? 0 : -1;
}

/* ── Output ──────────────────────────────────────────────────────────── */

int ipv6_route_source(const ip6_t *destination, network_interface_t *interface, ip6_t *source, uint32_t *mtu) {
    ipv6_route_result_t route;
    int result = ipv6_route_lookup(destination, interface, &route);
    if (result < 0) return result;
    result = ipv6_select_source(destination, route.interface, source);
    if (result < 0) return result;
    if (mtu) *mtu = route_path_mtu(destination, route.interface);
    return 0;
}

static uint32_t link_mtu(const network_interface_t *interface, const ip6_t *destination) {
    uint32_t mtu = route_path_mtu(destination, interface);
    if (interface->ipv6 && interface->ipv6->mtu && interface->ipv6->mtu < mtu) mtu = interface->ipv6->mtu;
    return mtu < IPV6_MINIMUM_MTU ? IPV6_MINIMUM_MTU : mtu;
}

static uint8_t hop_limit_for(const network_interface_t *interface, const ip6_t *destination, const ip_send_options_t *options) {
    if (options && options->hop_limit) return options->hop_limit;
    if (ip6_is_multicast(destination)) return MULTICAST_HOP_LIMIT;
    return interface->ipv6 && interface->ipv6->hop_limit ? interface->ipv6->hop_limit : IPV6_DEFAULT_HOP_LIMIT;
}

static void push_header(network_packet_t *packet, const ipv6_header_t *template, uint8_t next_header) {
    ipv6_header_t *header = (ipv6_header_t *)network_packet_push(packet, IPV6_HEADER_LENGTH);
    *header = *template;
    header->payload_length = htons((uint16_t)(packet->length - IPV6_HEADER_LENGTH));
    header->next_header = next_header;
}

/* RFC 8200 4.5: the source fragments to the path MTU with one random identification per datagram (RFC 7739). */
static void send_fragments(network_packet_t *packet, const ipv6_header_t *template, const ipv6_route_result_t *route, uint32_t mtu) {
    uint32_t piece_size = (mtu - IPV6_HEADER_LENGTH - IPV6_FRAGMENT_HEADER_LENGTH) & ~7u;
    uint32_t identification = network_random();
    for (uint32_t offset = 0; offset < packet->length; offset += piece_size) {
        uint32_t piece = packet->length - offset < piece_size ? packet->length - offset : piece_size;
        network_packet_t *fragment = network_packet_allocate(ETHERNET_HEADER_LENGTH + IPV6_HEADER_LENGTH + IPV6_FRAGMENT_HEADER_LENGTH, piece);
        if (!fragment) break;
        memory_copy(fragment->data, packet->data + offset, piece);
        uint8_t *header = network_packet_push(fragment, IPV6_FRAGMENT_HEADER_LENGTH);
        uint16_t offset_and_flags = (uint16_t)(offset | (offset + piece < packet->length ? FRAGMENT_MORE : 0));
        header[0] = template->next_header;
        header[1] = 0;
        header[2] = (uint8_t)(offset_and_flags >> 8);
        header[3] = (uint8_t)offset_and_flags;
        memory_copy(header + 4, &identification, sizeof(identification));
        push_header(fragment, template, IPV6_NEXT_FRAGMENT);
        neighbour_output_ipv6(route->interface, &route->next_hop, fragment);
    }
    network_packet_free(packet);
}

int ipv6_send(network_packet_t *packet, const ip_flow_t *flow, const ip_send_options_t *options) {
    ipv6_route_result_t route;
    network_interface_t *forced = options ? options->interface : NULL;
    if (ipv6_route_lookup(&flow->destination, forced, &route) < 0) { network_packet_free(packet); return -ENETUNREACH; }
    if (!network_interface_is_running(route.interface)) { network_packet_free(packet); return -ENETDOWN; }
    ip6_t source = ip6_is_any(&flow->source) ? ip6_unspecified() : flow->source;
    if (ip6_is_unspecified(&source) && !(options && options->unspecified_source) &&
        ipv6_select_source(&flow->destination, route.interface, &source) < 0) {
        network_packet_free(packet);
        return -EADDRNOTAVAIL;
    }
    uint32_t traffic_class = options ? options->traffic_class : 0;
    ipv6_header_t template = {
        .version_class_flow = htonl(6u << 28 | traffic_class << 20 | (ipv6_flow_hash(&source, &flow->destination) & 0xFFFFF)),
        .next_header = flow->protocol, .hop_limit = hop_limit_for(route.interface, &flow->destination, options),
        .source = source, .destination = flow->destination,
    };
    firewall_packet_t filtered = { route.interface, source, flow->destination, flow->protocol, packet->data, packet->length };
    if (firewall_filter(FIREWALL_LOCAL_OUT, &filtered) != FIREWALL_ACCEPT) { network_packet_free(packet); return -EPERM; }   // NF_DROP on output
    uint32_t mtu = route.interface->hardware_type == ARPHRD_LOOPBACK ? route.interface->mtu : link_mtu(route.interface, &flow->destination);
    if (packet->length + IPV6_HEADER_LENGTH <= mtu) {
        push_header(packet, &template, flow->protocol);
        neighbour_output_ipv6(route.interface, &route.next_hop, packet);
        return 0;
    }
    if ((options && options->dont_fragment) || packet->length > IPV6_MAXIMUM_PAYLOAD) { network_packet_free(packet); return -EMSGSIZE; }
    send_fragments(packet, &template, &route, mtu);
    return 0;
}

/* ── Text ────────────────────────────────────────────────────────────── */

static uint32_t append_hexadecimal(char *text, uint32_t used, uint32_t capacity, uint16_t value) {
    char digits[4];
    int count = 0;
    do { digits[count++] = "0123456789abcdef"[value & 0xF]; value >>= 4; } while (value);
    while (count && used + 1 < capacity) text[used++] = digits[--count];
    return used;
}

uint32_t ipv6_address_to_text(const ip6_t *address, char *text, uint32_t capacity) {
    int best_start = -1, best_length = 0;
    for (int group = 0; group < 8;) {
        if (address->halves[group]) { group++; continue; }
        int start = group;
        while (group < 8 && !address->halves[group]) group++;
        if (group - start > best_length) { best_start = start; best_length = group - start; }
    }
    if (best_length < 2) best_start = -1;   // RFC 5952 4.2.2: a single zero group is not shortened
    uint32_t used = 0;
    for (int group = 0; group < 8; group++) {
        if (group == best_start) {
            if (used + 1 < capacity) text[used++] = ':';
            if (group == 0 && used + 1 < capacity) text[used++] = ':';
            group += best_length - 1;
            continue;
        }
        used = append_hexadecimal(text, used, capacity, ntohs(address->halves[group]));
        if (group < 7 && used + 1 < capacity) text[used++] = ':';
    }
    if (capacity) text[used] = '\0';
    return used;
}
