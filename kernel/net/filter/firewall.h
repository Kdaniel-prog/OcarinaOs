/* kernel/net/filter/firewall.h — stateful packet filter: one rule chain per hook (see docs/kernel/network-stack.md, "Packet filter"). */
#pragma once
#include "net/filter/conntrack/conntrack.h"

typedef enum { FIREWALL_INGRESS, FIREWALL_LOCAL_IN, FIREWALL_FORWARD, FIREWALL_LOCAL_OUT, FIREWALL_HOOK_COUNT } firewall_hook_t;

#define FIREWALL_DROP       0   // NF_DROP
#define FIREWALL_ACCEPT     1   // NF_ACCEPT
#define FIREWALL_RULE_LIMIT 256 // per chain

/* A rule matches when every set field matches; 0 (or an empty range) means any. */
typedef struct {
    uint32_t handle;                       // set by firewall_rule_insert
    uint8_t  family;                       // AF_INET, AF_INET6 or 0
    uint8_t  protocol;
    uint8_t  verdict;
    uint8_t  source_prefix, destination_prefix;   // bits of the mapped address: an IPv4 /n is 96 + n
    uint32_t interface_index;
    uint32_t states;                       // CONNTRACK_STATE_* bits
    ip6_t    source, destination;
    uint16_t source_port_minimum, source_port_maximum;
    uint16_t destination_port_minimum, destination_port_maximum;   // ICMP and ICMPv6: the message type
    uint64_t packets, bytes;
} firewall_rule_t;

/* FIREWALL_ACCEPT or FIREWALL_DROP; local in and local out also track connections. */
int  firewall_filter(firewall_hook_t hook, const firewall_packet_t *packet);
/* Inserts before position (past the end appends); returns the new handle or a negative errno. */
int  firewall_rule_insert(firewall_hook_t hook, const firewall_rule_t *rule, uint32_t position);
int  firewall_rule_delete(firewall_hook_t hook, uint32_t handle);   // 0 or -ENOENT
void firewall_set_policy(firewall_hook_t hook, uint8_t verdict);
/* The chain for dumps: its policy, policy counters and rules. */
typedef struct {
    uint8_t                policy;
    uint64_t               packets, bytes;   // packets the policy decided
    const firewall_rule_t *rules;
    uint32_t               count;
} firewall_chain_view_t;
firewall_chain_view_t firewall_chain(firewall_hook_t hook);
/* Installs the default rules: inbound denied except replies, loopback, neighbour discovery and DHCP answers. */
void firewall_initialize(void);
