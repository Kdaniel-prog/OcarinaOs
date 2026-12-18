/* kernel/net/ipv6/icmpv6/ndp.c — NDP: solicitations, advertisements, router discovery; MLDv2 reports for our groups (see docs/kernel/network-stack.md, "IPv6"). */
#include "ndp.h"
#include "icmpv6.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "net/core/neighbour/neighbour.h"
#include "net/dns/resolver.h"
#include "compatibility/linux/linux_uapi.h"

#define NDP_HOP_LIMIT                 255
#define NDP_MESSAGE_LENGTH            24     /* header, reserved word and target address */
#define ROUTER_ADVERTISEMENT_LENGTH   16
#define OPTION_SOURCE_LINK_ADDRESS    1
#define OPTION_TARGET_LINK_ADDRESS    2
#define OPTION_PREFIX_INFORMATION     3
#define OPTION_MTU                    5
#define OPTION_RECURSIVE_DNS_SERVER   25     /* RFC 8106 */
#define OPTION_UNIT                   8
#define LINK_ADDRESS_OPTION_LENGTH    8
#define PREFIX_OPTION_LENGTH          32
#define ADVERTISEMENT_ROUTER          0x80
#define ADVERTISEMENT_SOLICITED       0x40
#define ADVERTISEMENT_OVERRIDE        0x20
#define ROUTER_MANAGED                0x80
#define ROUTER_OTHER                  0x40
#define PREFIX_ON_LINK                0x80
#define PREFIX_AUTONOMOUS             0x40
#define MLD_HOP_LIMIT                 1
#define MLD_RECORD_IS_EXCLUDE         2      /* RFC 3810 5.2.12: current state */
#define MLD_RECORD_TO_EXCLUDE         4      /* a change: we joined */
#define MLD_RECORD_LENGTH             20
#define MLD_REPORT_HEADER_LENGTH      8
#define ROUTER_ALERT_HEADER_LENGTH    8

static const ip6_t all_nodes = { .bytes = { 0xFF, 0x02, [15] = 1 } };
static const ip6_t all_routers = { .bytes = { 0xFF, 0x02, [15] = 2 } };
static const ip6_t all_mld_routers = { .bytes = { 0xFF, 0x02, [15] = 0x16 } };

static uint32_t read_u32(const uint8_t *bytes) { return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3]; }

static void put_link_address_option(uint8_t *option, uint8_t type, const network_interface_t *interface) {
    option[0] = type;
    option[1] = 1;
    memory_copy(option + 2, interface->mac_address, MAC_ADDRESS_LENGTH);
}

/* RFC 4861 4.6: every option has a non-zero length; returns 0 when the options are malformed. */
static int options_valid(const uint8_t *options, uint32_t length) {
    for (uint32_t position = 0; position < length;) {
        if (position + 2 > length || !options[position + 1] || position + options[position + 1] * OPTION_UNIT > length) return 0;
        position += options[position + 1] * OPTION_UNIT;
    }
    return 1;
}

/* The MAC in the first link-layer address option of the type, NULL if there is none. */
static const uint8_t *link_address_option(const uint8_t *options, uint32_t length, uint8_t type) {
    for (uint32_t position = 0; position + LINK_ADDRESS_OPTION_LENGTH <= length; position += options[position + 1] * OPTION_UNIT)
        if (options[position] == type && options[position + 1] == 1) return options + position + 2;
    return NULL;
}

static void send_on_link(network_interface_t *interface, icmpv6_message_t *message) {
    message->interface = interface;
    message->hop_limit = NDP_HOP_LIMIT;
    icmpv6_send(message);
}

/* ── Solicitations ───────────────────────────────────────────────────── */

void ndp_send_neighbour_solicitation(network_interface_t *interface, const ip6_t *target, const uint8_t *unicast_mac) {
    uint8_t message[NDP_MESSAGE_LENGTH + LINK_ADDRESS_OPTION_LENGTH] = { ICMPV6_NEIGHBOUR_SOLICITATION };
    memory_copy(message + 8, target, sizeof(ip6_t));
    put_link_address_option(message + NDP_MESSAGE_LENGTH, OPTION_SOURCE_LINK_ADDRESS, interface);
    icmpv6_message_t outgoing = { .destination = unicast_mac ? *target : ipv6_solicited_node(target), .message = message,
                                  .length = sizeof(message) };
    if (ipv6_select_source(target, interface, &outgoing.source) < 0) return;
    send_on_link(interface, &outgoing);
}

void ndp_send_duplicate_probe(network_interface_t *interface, const ip6_t *tentative) {
    uint8_t message[NDP_MESSAGE_LENGTH] = { ICMPV6_NEIGHBOUR_SOLICITATION };
    memory_copy(message + 8, tentative, sizeof(ip6_t));
    icmpv6_message_t outgoing = { .destination = ipv6_solicited_node(tentative), .unspecified_source = 1, .message = message,
                                  .length = sizeof(message) };
    send_on_link(interface, &outgoing);
}

void ndp_send_router_solicitation(network_interface_t *interface) {
    uint8_t message[8 + LINK_ADDRESS_OPTION_LENGTH] = { ICMPV6_ROUTER_SOLICITATION };
    const ipv6_address_t *link_local = ipv6_link_local_address(interface);
    icmpv6_message_t outgoing = { .destination = all_routers, .message = message, .length = 8 };
    if (link_local) {
        // RFC 4861 4.1: the link-layer option only when the source is not ::.
        outgoing.source = link_local->address;
        put_link_address_option(message + 8, OPTION_SOURCE_LINK_ADDRESS, interface);
        outgoing.length = sizeof(message);
    } else {
        outgoing.unspecified_source = 1;
    }
    send_on_link(interface, &outgoing);
}

static void send_neighbour_advertisement(network_interface_t *interface, const ip6_t *target, const ip6_t *solicitor) {
    uint8_t message[NDP_MESSAGE_LENGTH + LINK_ADDRESS_OPTION_LENGTH] = { ICMPV6_NEIGHBOUR_ADVERTISEMENT };
    int to_all = ip6_is_unspecified(solicitor);   // RFC 4861 7.2.4: a DAD probe is answered to all nodes, unsolicited
    message[4] = (uint8_t)(ADVERTISEMENT_OVERRIDE | (to_all ? 0 : ADVERTISEMENT_SOLICITED));
    memory_copy(message + 8, target, sizeof(ip6_t));
    put_link_address_option(message + NDP_MESSAGE_LENGTH, OPTION_TARGET_LINK_ADDRESS, interface);
    icmpv6_message_t outgoing = { .source = *target, .destination = to_all ? all_nodes : *solicitor, .message = message,
                                  .length = sizeof(message) };
    send_on_link(interface, &outgoing);
}

/* ── Received messages ───────────────────────────────────────────────── */

static void neighbour_solicitation_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    ip6_t target;
    memory_copy(&target, message + 8, sizeof(target));
    if (ip6_is_multicast(&target)) return;
    const uint8_t *mac = link_address_option(message + NDP_MESSAGE_LENGTH, length - NDP_MESSAGE_LENGTH, OPTION_SOURCE_LINK_ADDRESS);
    int probe = ip6_is_unspecified(&information->source);
    if (probe && (mac || !information->multicast)) return;   // RFC 4861 7.1.1
    const ipv6_address_t *address = ipv6_address_find(information->interface, &target);
    if (!address) return;
    if (address->flags & IFA_F_TENTATIVE) {
        // RFC 4862 5.4.3: another node probes for our tentative address.
        if (probe) addrconf_duplicate_detected(information->interface, &target);
        return;
    }
    if (!probe && mac) neighbour_ndp_update(information->interface, &information->source, mac, NEIGHBOUR_UPDATE_CREATE);
    send_neighbour_advertisement(information->interface, &target, &information->source);
}

static void neighbour_advertisement_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    ip6_t target;
    memory_copy(&target, message + 8, sizeof(target));
    uint8_t flags = message[4];
    if (ip6_is_multicast(&target) || (information->multicast && (flags & ADVERTISEMENT_SOLICITED))) return;
    const ipv6_address_t *address = ipv6_address_find(information->interface, &target);
    if (address) {
        if (address->flags & IFA_F_TENTATIVE) addrconf_duplicate_detected(information->interface, &target);
        return;
    }
    const uint8_t *mac = link_address_option(message + NDP_MESSAGE_LENGTH, length - NDP_MESSAGE_LENGTH, OPTION_TARGET_LINK_ADDRESS);
    if (!mac) return;   // Ethernet advertisements carry the target address (RFC 4861 4.4 "MUST be included" for multicast)
    uint32_t update = ((flags & ADVERTISEMENT_SOLICITED) ? NEIGHBOUR_UPDATE_SOLICITED : 0) |
                      ((flags & ADVERTISEMENT_OVERRIDE) ? NEIGHBOUR_UPDATE_OVERRIDE : 0);
    neighbour_ndp_update(information->interface, &target, mac, update);
}

static void prefix_option_receive(network_interface_t *interface, const uint8_t *option) {
    addrconf_prefix_t prefix = {
        .prefix_length = option[2], .on_link = (option[3] & PREFIX_ON_LINK) != 0, .autonomous = (option[3] & PREFIX_AUTONOMOUS) != 0,
        .valid_lifetime = read_u32(option + 4), .preferred_lifetime = read_u32(option + 8),
    };
    memory_copy(&prefix.prefix, option + 16, sizeof(ip6_t));
    if (prefix.prefix_length > 128) return;
    addrconf_prefix(interface, &prefix);
}

/* RFC 8106 5.1: the servers of one RDNSS option, written to resolv.conf for their lifetime. */
static void name_server_option_receive(network_interface_t *interface, const uint8_t *option) {
    uint32_t count = (option[1] - 1u) / 2;
    if (!count) return;
    ip6_t servers[RESOLVER_SERVERS_MAXIMUM];
    uint32_t lifetime = read_u32(option + 4);
    uint32_t used = !lifetime ? 0 : count < RESOLVER_SERVERS_MAXIMUM ? count : RESOLVER_SERVERS_MAXIMUM;   // lifetime 0 withdraws them
    for (uint32_t server = 0; server < used; server++) memory_copy(&servers[server], option + 8 + server * sizeof(ip6_t), sizeof(ip6_t));
    resolver_contribution_t contribution = { servers, (int)used, NULL, lifetime };
    resolver_set(interface, RESOLVER_SOURCE_ROUTER_ADVERTISEMENT, &contribution);
}

static void router_options_receive(network_interface_t *interface, const uint8_t *options, uint32_t length, addrconf_advertisement_t *advertisement) {
    for (uint32_t position = 0; position < length; position += options[position + 1] * OPTION_UNIT) {
        const uint8_t *option = options + position;
        uint32_t option_length = option[1] * OPTION_UNIT;
        if (option[0] == OPTION_SOURCE_LINK_ADDRESS && option_length == LINK_ADDRESS_OPTION_LENGTH)
            neighbour_ndp_update(interface, &advertisement->router, option + 2, NEIGHBOUR_UPDATE_CREATE);
        else if (option[0] == OPTION_PREFIX_INFORMATION && option_length == PREFIX_OPTION_LENGTH)
            prefix_option_receive(interface, option);
        else if (option[0] == OPTION_MTU && option_length == OPTION_UNIT)
            advertisement->mtu = read_u32(option + 4);
        else if (option[0] == OPTION_RECURSIVE_DNS_SERVER && option_length >= 3 * OPTION_UNIT)
            name_server_option_receive(interface, option);
    }
}

static void router_advertisement_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    if (!ip6_is_link_local(&information->source) || length < ROUTER_ADVERTISEMENT_LENGTH) return;   // RFC 4861 6.1.2
    addrconf_advertisement_t advertisement = {
        .router = information->source, .hop_limit = message[4],
        .managed = (message[5] & ROUTER_MANAGED) != 0, .other_configuration = (message[5] & ROUTER_OTHER) != 0,
        .router_lifetime = (uint32_t)(message[6] << 8 | message[7]), .retransmit_milliseconds = read_u32(message + 12),
    };
    router_options_receive(information->interface, message + ROUTER_ADVERTISEMENT_LENGTH, length - ROUTER_ADVERTISEMENT_LENGTH,
                           &advertisement);
    addrconf_router_advertisement(information->interface, &advertisement);
}

/* RFC 3810 5.1.3: the maximum response code is milliseconds below 32768, a floating-point value above. */
static void query_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    if (length < NDP_MESSAGE_LENGTH || information->hop_limit != MLD_HOP_LIMIT || !ip6_is_link_local(&information->source)) return;
    uint32_t code = (uint32_t)(message[4] << 8 | message[5]);
    uint32_t delay = code < 32768 ? code : ((code & 0x0FFF) | 0x1000) << (((code >> 12) & 0x7) + 3);
    addrconf_schedule_report(information->interface, delay);
}

void ndp_receive(const ipv6_receive_information_t *information, const uint8_t *message, uint32_t length) {
    uint8_t type = message[0];
    if (type == ICMPV6_MLD_QUERY) { query_receive(information, message, length); return; }
    if (information->hop_limit != NDP_HOP_LIMIT || message[1] != 0) return;   // RFC 4861 6.1 and 7.1: off-link senders are ignored
    if (!information->interface->ipv6 || information->interface->hardware_type == ARPHRD_LOOPBACK) return;
    uint32_t options_offset = type == ICMPV6_ROUTER_ADVERTISEMENT ? ROUTER_ADVERTISEMENT_LENGTH : NDP_MESSAGE_LENGTH;
    if (length < options_offset || !options_valid(message + options_offset, length - options_offset)) return;
    switch (type) {
    case ICMPV6_NEIGHBOUR_SOLICITATION:  neighbour_solicitation_receive(information, message, length); break;
    case ICMPV6_NEIGHBOUR_ADVERTISEMENT: neighbour_advertisement_receive(information, message, length); break;
    case ICMPV6_ROUTER_ADVERTISEMENT:    router_advertisement_receive(information, message, length); break;
    default: break;
    }
}

/* ── MLDv2 ───────────────────────────────────────────────────────────── */

/* The distinct solicited-node groups of the interface's addresses (at most one per address). */
static int listened_groups(const network_interface_t *interface, ip6_t groups[IPV6_ADDRESSES_MAXIMUM]) {
    int count = 0;
    for (int index = 0; index < interface->ipv6->address_count; index++) {
        ip6_t group = ipv6_solicited_node(&interface->ipv6->addresses[index].address);
        int known = 0;
        for (int existing = 0; existing < count && !known; existing++) known = ip6_equal(&groups[existing], &group);
        if (!known) groups[count++] = group;
    }
    return count;
}

void mld_send_report(network_interface_t *interface, int answer) {
    if (!interface->ipv6 || interface->hardware_type == ARPHRD_LOOPBACK || !network_interface_is_running(interface)) return;
    ip6_t groups[IPV6_ADDRESSES_MAXIMUM];
    int count = listened_groups(interface, groups);
    if (!count) return;
    uint32_t report_length = MLD_REPORT_HEADER_LENGTH + (uint32_t)count * MLD_RECORD_LENGTH;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, ROUTER_ALERT_HEADER_LENGTH + report_length);
    if (!packet) return;
    // Hop-by-hop header with the MLD router alert (RFC 2711) and a PadN option filling it to eight bytes.
    static const uint8_t router_alert[ROUTER_ALERT_HEADER_LENGTH] = { IP_PROTOCOL_ICMPV6, 0, 5, 2, 0, 0, 1, 0 };
    memory_copy(packet->data, router_alert, sizeof(router_alert));
    uint8_t *report = packet->data + ROUTER_ALERT_HEADER_LENGTH;
    memory_set(report, 0, report_length);
    report[0] = ICMPV6_MLDV2_REPORT;
    report[7] = (uint8_t)count;
    for (int group = 0; group < count; group++) {
        uint8_t *record = report + MLD_REPORT_HEADER_LENGTH + group * MLD_RECORD_LENGTH;
        record[0] = answer ? MLD_RECORD_IS_EXCLUDE : MLD_RECORD_TO_EXCLUDE;
        memory_copy(record + 4, &groups[group], sizeof(ip6_t));
    }
    const ipv6_address_t *link_local = ipv6_link_local_address(interface);
    ip_flow_t flow = { link_local ? link_local->address : ip6_unspecified(), all_mld_routers, IP_PROTOCOL_ICMPV6 };
    uint16_t checksum = transport_checksum(&flow, report, report_length);
    memory_copy(report + 2, &checksum, sizeof(checksum));
    flow.protocol = IPV6_NEXT_HOP_BY_HOP;
    ip_send_options_t options = { .hop_limit = MLD_HOP_LIMIT, .interface = interface, .unspecified_source = !link_local };
    ipv6_send(packet, &flow, &options);
}
