/* kernel/net/filter/firewall.c — packet filter chains evaluated in order, first match wins, with ct state from conntrack (see docs/kernel/network-stack.md, "Packet filter"). */
#include "firewall.h"
#include "net/ipv4/icmp/icmp.h"
#include "net/ipv6/icmpv6/icmpv6.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define LOOPBACK_INDEX   1
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68
#define DHCPV6_SERVER_PORT 547
#define DHCPV6_CLIENT_PORT 546

#define NO_RULE UINT32_MAX

/* A rule for one protocol and one destination port (or ICMP type), found by binary search on key. */
typedef struct {
    uint32_t key;     // protocol << 16 | port
    uint32_t index;
} firewall_exact_t;

/* Rules in order plus their compiled index: exact rules sorted by (key, index), every other rule in the general list. */
typedef struct {
    firewall_rule_t  *rules;
    uint32_t          count, capacity;
    uint8_t           policy;
    uint64_t          packets, bytes;
    uint32_t         *general;
    firewall_exact_t *exact;
    uint32_t          general_count, exact_count;
} firewall_chain_t;

static firewall_chain_t chains[FIREWALL_HOOK_COUNT] = { [0 ... FIREWALL_HOOK_COUNT - 1] = { .policy = FIREWALL_ACCEPT } };
static uint32_t next_handle = 1;

static int prefix_matches(const ip6_t *address, const ip6_t *prefix, uint8_t bits) {
    uint32_t whole = bits / 8, rest = bits % 8;
    if (memory_compare(address, prefix, whole) != 0) return 0;
    if (!rest) return 1;
    uint8_t mask = (uint8_t)(0xFF << (8 - rest));
    return (address->bytes[whole] & mask) == (prefix->bytes[whole] & mask);
}

static int port_matches(uint16_t port, uint16_t minimum, uint16_t maximum) {
    return minimum > maximum || (port >= minimum && port <= maximum);
}

static int any_ports(const firewall_rule_t *rule) {
    return rule->source_port_minimum > rule->source_port_maximum && rule->destination_port_minimum > rule->destination_port_maximum;
}

/* Ports of TCP and UDP, the type of ICMP; rules with ports never match a later fragment. */
static int transport_matches(const firewall_rule_t *rule, const firewall_packet_t *packet) {
    if (any_ports(rule)) return 1;
    if (!packet->payload) return 0;
    if (packet->protocol == IP_PROTOCOL_ICMP || packet->protocol == IP_PROTOCOL_ICMPV6)
        return packet->length >= 1 && port_matches(packet->payload[0], rule->destination_port_minimum, rule->destination_port_maximum);
    if ((packet->protocol != IP_PROTOCOL_TCP && packet->protocol != IP_PROTOCOL_UDP) || packet->length < 4) return 0;
    uint16_t source = (uint16_t)(packet->payload[0] << 8 | packet->payload[1]);
    uint16_t destination = (uint16_t)(packet->payload[2] << 8 | packet->payload[3]);
    return port_matches(source, rule->source_port_minimum, rule->source_port_maximum) &&
           port_matches(destination, rule->destination_port_minimum, rule->destination_port_maximum);
}

static int rule_matches(const firewall_rule_t *rule, const firewall_packet_t *packet, uint32_t state) {
    if (rule->family && (rule->family == AF_INET) != ip6_is_v4_mapped(&packet->destination)) return 0;
    if (rule->protocol && rule->protocol != packet->protocol) return 0;
    if (rule->interface_index && (!packet->interface || (uint32_t)packet->interface->index != rule->interface_index)) return 0;
    if (rule->states && !(rule->states & state)) return 0;
    if (!prefix_matches(&packet->source, &rule->source, rule->source_prefix)) return 0;
    if (!prefix_matches(&packet->destination, &rule->destination, rule->destination_prefix)) return 0;
    return transport_matches(rule, packet);
}

static int exact_rule(const firewall_rule_t *rule) {
    return rule->protocol && rule->destination_port_minimum == rule->destination_port_maximum;
}

static uint32_t rule_key(uint8_t protocol, uint16_t port) { return (uint32_t)protocol << 16 | port; }

/* Rebuilds the index after a change, an insertion sort into arrays sized with the rules (at most 256, changed rarely). */
static void compile(firewall_chain_t *chain) {
    uint32_t *general = chain->general, general_count = 0, exact_count = 0;
    firewall_exact_t *exact = chain->exact;
    for (uint32_t index = 0; index < chain->count; index++) {
        const firewall_rule_t *rule = &chain->rules[index];
        if (!exact_rule(rule)) { general[general_count++] = index; continue; }
        firewall_exact_t entry = { rule_key(rule->protocol, rule->destination_port_minimum), index };
        uint32_t position = exact_count++;
        while (position && exact[position - 1].key > entry.key) { exact[position] = exact[position - 1]; position--; }
        exact[position] = entry;
    }
    chain->general_count = general_count;
    chain->exact_count = exact_count;
}

/* The first exact entry for key, by binary search; exact_count when the packet has no port or type. */
static uint32_t first_exact(const firewall_chain_t *chain, const firewall_packet_t *packet, uint32_t *key) {
    if (!packet->payload) return chain->exact_count;
    if (packet->protocol == IP_PROTOCOL_ICMP || packet->protocol == IP_PROTOCOL_ICMPV6) {
        if (packet->length < 1) return chain->exact_count;
        *key = rule_key(packet->protocol, packet->payload[0]);
    } else if ((packet->protocol == IP_PROTOCOL_TCP || packet->protocol == IP_PROTOCOL_UDP) && packet->length >= 4) {
        *key = rule_key(packet->protocol, (uint16_t)(packet->payload[2] << 8 | packet->payload[3]));
    } else {
        return chain->exact_count;
    }
    uint32_t low = 0, high = chain->exact_count;
    while (low < high) {
        uint32_t middle = (low + high) / 2;
        if (chain->exact[middle].key < *key) low = middle + 1; else high = middle;
    }
    return low;
}

/* First match in rule order: the general rules merged with the exact rules for the packet's protocol and port. */
static int evaluate(firewall_chain_t *chain, const firewall_packet_t *packet, uint32_t state) {
    uint32_t key = 0, exact = first_exact(chain, packet, &key), general = 0;
    for (;;) {
        uint32_t next_general = general < chain->general_count ? chain->general[general] : NO_RULE;
        uint32_t next_exact = exact < chain->exact_count && chain->exact[exact].key == key ? chain->exact[exact].index : NO_RULE;
        uint32_t index = next_general < next_exact ? next_general : next_exact;
        if (index == NO_RULE) break;
        if (index == next_general) general++; else exact++;
        firewall_rule_t *rule = &chain->rules[index];
        if (!rule_matches(rule, packet, state)) continue;
        rule->packets++;
        rule->bytes += packet->length;
        return rule->verdict;
    }
    chain->packets++;
    chain->bytes += packet->length;
    return chain->policy;
}

int firewall_filter(firewall_hook_t hook, const firewall_packet_t *packet) {
    firewall_chain_t *chain = &chains[hook];
    int tracking = hook == FIREWALL_LOCAL_IN || hook == FIREWALL_LOCAL_OUT;
    if (!tracking && !chain->count && chain->policy == FIREWALL_ACCEPT) return FIREWALL_ACCEPT;
    conntrack_packet_t tracked;
    uint32_t state = conntrack_lookup(packet, &tracked);
    int verdict = evaluate(chain, packet, state);
    if (verdict == FIREWALL_ACCEPT && tracking) conntrack_confirm(&tracked);
    return verdict;
}

static int grow_chain(firewall_chain_t *chain) {
    uint32_t capacity = chain->capacity ? chain->capacity * 2 : 8;
    firewall_rule_t *rules = kmalloc(capacity * sizeof(firewall_rule_t));
    uint32_t *general = kmalloc(capacity * sizeof(uint32_t));
    firewall_exact_t *exact = kmalloc(capacity * sizeof(firewall_exact_t));
    if (!rules || !general || !exact) { kfree(rules); kfree(general); kfree(exact); return -ENOMEM; }
    memory_copy(rules, chain->rules, chain->count * sizeof(firewall_rule_t));
    kfree(chain->rules); kfree(chain->general); kfree(chain->exact);
    chain->rules = rules;
    chain->general = general;
    chain->exact = exact;
    chain->capacity = capacity;
    return 0;
}

int firewall_rule_insert(firewall_hook_t hook, const firewall_rule_t *rule, uint32_t position) {
    firewall_chain_t *chain = &chains[hook];
    if (chain->count >= FIREWALL_RULE_LIMIT) return -ENOSPC;
    if (chain->count == chain->capacity && grow_chain(chain) < 0) return -ENOMEM;
    if (position > chain->count) position = chain->count;
    for (uint32_t index = chain->count; index > position; index--) chain->rules[index] = chain->rules[index - 1];
    chain->rules[position] = *rule;
    chain->rules[position].handle = next_handle++;
    chain->rules[position].packets = chain->rules[position].bytes = 0;
    chain->count++;
    compile(chain);
    return (int)chain->rules[position].handle;
}

int firewall_rule_delete(firewall_hook_t hook, uint32_t handle) {
    firewall_chain_t *chain = &chains[hook];
    for (uint32_t index = 0; index < chain->count; index++) {
        if (chain->rules[index].handle != handle) continue;
        for (uint32_t next = index + 1; next < chain->count; next++) chain->rules[next - 1] = chain->rules[next];
        chain->count--;
        compile(chain);
        return 0;
    }
    return -ENOENT;
}

void firewall_set_policy(firewall_hook_t hook, uint8_t verdict) { chains[hook].policy = verdict; }

firewall_chain_view_t firewall_chain(firewall_hook_t hook) {
    const firewall_chain_t *chain = &chains[hook];
    return (firewall_chain_view_t){ chain->policy, chain->packets, chain->bytes, chain->rules, chain->count };
}

/* A rule with every port range empty (any port). */
static firewall_rule_t any_rule(uint8_t verdict) {
    firewall_rule_t rule;
    memory_set(&rule, 0, sizeof(rule));
    rule.verdict = verdict;
    rule.source_port_minimum = rule.destination_port_minimum = 1;
    return rule;
}

static void append_udp_ports(uint8_t family, uint16_t source_port, uint16_t destination_port) {
    firewall_rule_t rule = any_rule(FIREWALL_ACCEPT);
    rule.family = family;
    rule.protocol = IP_PROTOCOL_UDP;
    rule.source_port_minimum = rule.source_port_maximum = source_port;
    rule.destination_port_minimum = rule.destination_port_maximum = destination_port;
    firewall_rule_insert(FIREWALL_LOCAL_IN, &rule, FIREWALL_RULE_LIMIT);
}

void firewall_initialize(void) {
    chains[FIREWALL_LOCAL_IN].policy = chains[FIREWALL_FORWARD].policy = FIREWALL_DROP;
    firewall_rule_t rule = any_rule(FIREWALL_ACCEPT);
    rule.states = CONNTRACK_STATE_ESTABLISHED | CONNTRACK_STATE_RELATED;
    firewall_rule_insert(FIREWALL_LOCAL_IN, &rule, FIREWALL_RULE_LIMIT);
    rule = any_rule(FIREWALL_DROP);
    rule.states = CONNTRACK_STATE_INVALID;
    firewall_rule_insert(FIREWALL_LOCAL_IN, &rule, FIREWALL_RULE_LIMIT);
    rule = any_rule(FIREWALL_ACCEPT);
    rule.interface_index = LOOPBACK_INDEX;
    firewall_rule_insert(FIREWALL_LOCAL_IN, &rule, FIREWALL_RULE_LIMIT);
    rule = any_rule(FIREWALL_ACCEPT);   // RFC 4890 4.4.1: MLD and neighbour discovery must pass
    rule.family = AF_INET6;
    rule.protocol = IP_PROTOCOL_ICMPV6;
    rule.destination_port_minimum = ICMPV6_MLD_QUERY;
    rule.destination_port_maximum = ICMPV6_REDIRECT;
    firewall_rule_insert(FIREWALL_LOCAL_IN, &rule, FIREWALL_RULE_LIMIT);
    rule = any_rule(FIREWALL_ACCEPT);   // like ufw: a host answers ping
    rule.family = AF_INET;
    rule.protocol = IP_PROTOCOL_ICMP;
    rule.destination_port_minimum = rule.destination_port_maximum = ICMP_ECHO_REQUEST;
    firewall_rule_insert(FIREWALL_LOCAL_IN, &rule, FIREWALL_RULE_LIMIT);
    append_udp_ports(AF_INET, DHCP_SERVER_PORT, DHCP_CLIENT_PORT);    // a server's answer, before any state exists
    append_udp_ports(AF_INET6, DHCPV6_SERVER_PORT, DHCPV6_CLIENT_PORT);
    append_udp_ports(AF_INET, DHCP_CLIENT_PORT, DHCP_SERVER_PORT);    // a client's request reaches a DHCP server on this host (udhcpd on a Wi-Fi AP)
    append_udp_ports(AF_INET6, DHCPV6_CLIENT_PORT, DHCPV6_SERVER_PORT);
}
