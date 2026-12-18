/* kernel/compatibility/linux/network/netlink/firewall_netlink.c — the "ocarina_fw" generic netlink family: packet filter rules and policies (see docs/kernel/network-stack.md, "Packet filter"). */
#include "firewall_netlink.h"
#include "generic_netlink.h"
#include "compatibility/linux/linux_uapi.h"
#include "net/filter/firewall.h"
#include "net/core/network_lock.h"
#include "mm/heap/heap.h"

#define FIREWALL_FAMILY_VERSION       1
#define FIREWALL_COMMAND_GET          1   // dump: one SET_POLICY message per chain, then its NEW_RULE messages
#define FIREWALL_COMMAND_NEW_RULE     2
#define FIREWALL_COMMAND_DELETE_RULE  3
#define FIREWALL_COMMAND_SET_POLICY   4
#define FIREWALL_ATTRIBUTE_HOOK       1
#define FIREWALL_ATTRIBUTE_POLICY     2
#define FIREWALL_ATTRIBUTE_HANDLE     3
#define FIREWALL_ATTRIBUTE_POSITION   4
#define FIREWALL_ATTRIBUTE_FAMILY     5
#define FIREWALL_ATTRIBUTE_PROTOCOL   6
#define FIREWALL_ATTRIBUTE_INTERFACE  7
#define FIREWALL_ATTRIBUTE_SOURCE     8
#define FIREWALL_ATTRIBUTE_SOURCE_PREFIX 9
#define FIREWALL_ATTRIBUTE_DESTINATION 10
#define FIREWALL_ATTRIBUTE_DESTINATION_PREFIX 11
#define FIREWALL_ATTRIBUTE_SOURCE_PORTS 12        // minimum << 16 | maximum
#define FIREWALL_ATTRIBUTE_DESTINATION_PORTS 13   // ICMP and ICMPv6: type range
#define FIREWALL_ATTRIBUTE_STATES     14
#define FIREWALL_ATTRIBUTE_VERDICT    15
#define FIREWALL_ATTRIBUTE_PACKETS    16
#define FIREWALL_ATTRIBUTE_BYTES      17
#define FIREWALL_ATTRIBUTE_MAXIMUM    17
#define GENL_CMD_CAP_DO               0x02
#define GENL_CMD_CAP_DUMP             0x04
#define IPV4_MAPPED_PREFIX            96

/* ── Requests ────────────────────────────────────────────────────── */

static int read_u32(const netlink_request_view_t *view, uint16_t type, uint32_t *value) {
    return netlink_attribute_copy(view, type, value, sizeof(*value));
}

static int read_hook(const netlink_request_view_t *view, firewall_hook_t *hook) {
    uint32_t value;
    if (read_u32(view, FIREWALL_ATTRIBUTE_HOOK, &value) != 1 || value >= FIREWALL_HOOK_COUNT) return -EINVAL;
    *hook = (firewall_hook_t)value;
    return 0;
}

/* A 4-byte IPv4 or 16-byte IPv6 address with its prefix length (the full length when absent). */
static int read_prefix(const netlink_request_view_t *view, uint16_t type, ip6_t *address, uint8_t *prefix) {
    const struct nlattr *attribute = netlink_attribute_find(view->header, view->family_length, type);
    if (!attribute) return 0;
    uint32_t length = attribute->nla_len - sizeof(struct nlattr), bits = length * 8;
    if (length != 4 && length != sizeof(ip6_t)) return -EINVAL;
    int given = read_u32(view, (uint16_t)(type + 1), &bits);
    if (given < 0 || bits > length * 8) return -EINVAL;
    if (length == 4) {
        uint32_t ipv4;
        memory_copy(&ipv4, attribute + 1, 4);
        *address = ip6_from_ip4(ipv4);
        bits += IPV4_MAPPED_PREFIX;
    } else {
        memory_copy(address, attribute + 1, sizeof(ip6_t));
    }
    *prefix = (uint8_t)bits;
    return 0;
}

static int read_ports(const netlink_request_view_t *view, uint16_t type, uint16_t *minimum, uint16_t *maximum) {
    uint32_t value;
    int given = read_u32(view, type, &value);
    if (given <= 0) return given;
    *minimum = (uint16_t)(value >> 16);
    *maximum = (uint16_t)value;
    return *minimum <= *maximum ? 0 : -EINVAL;
}

static int read_rule(const netlink_request_view_t *view, firewall_rule_t *rule) {
    uint32_t family = 0, protocol = 0, verdict;
    memory_set(rule, 0, sizeof(*rule));
    rule->source_port_minimum = rule->destination_port_minimum = 1;   // empty ranges: any port
    if (read_u32(view, FIREWALL_ATTRIBUTE_VERDICT, &verdict) != 1 || verdict > FIREWALL_ACCEPT) return -EINVAL;
    if (read_u32(view, FIREWALL_ATTRIBUTE_FAMILY, &family) < 0 || (family && family != AF_INET && family != AF_INET6)) return -EINVAL;
    if (read_u32(view, FIREWALL_ATTRIBUTE_PROTOCOL, &protocol) < 0 || protocol > 255) return -EINVAL;
    if (read_u32(view, FIREWALL_ATTRIBUTE_INTERFACE, &rule->interface_index) < 0) return -EINVAL;
    if (read_u32(view, FIREWALL_ATTRIBUTE_STATES, &rule->states) < 0) return -EINVAL;
    rule->verdict = (uint8_t)verdict;
    rule->family = (uint8_t)family;
    rule->protocol = (uint8_t)protocol;
    if (read_prefix(view, FIREWALL_ATTRIBUTE_SOURCE, &rule->source, &rule->source_prefix) < 0) return -EINVAL;
    if (read_prefix(view, FIREWALL_ATTRIBUTE_DESTINATION, &rule->destination, &rule->destination_prefix) < 0) return -EINVAL;
    if (read_ports(view, FIREWALL_ATTRIBUTE_SOURCE_PORTS, &rule->source_port_minimum, &rule->source_port_maximum) < 0) return -EINVAL;
    return read_ports(view, FIREWALL_ATTRIBUTE_DESTINATION_PORTS, &rule->destination_port_minimum, &rule->destination_port_maximum);
}

static int new_rule(const netlink_request_view_t *view) {
    firewall_hook_t hook;
    firewall_rule_t rule;
    uint32_t position = FIREWALL_RULE_LIMIT;
    if (read_hook(view, &hook) < 0 || read_rule(view, &rule) < 0) return -EINVAL;
    if (read_u32(view, FIREWALL_ATTRIBUTE_POSITION, &position) < 0) return -EINVAL;
    network_lock_acquire();
    int result = firewall_rule_insert(hook, &rule, position);
    network_lock_release();
    return result < 0 ? result : 0;
}

static int delete_rule(const netlink_request_view_t *view) {
    firewall_hook_t hook;
    uint32_t handle;
    if (read_hook(view, &hook) < 0 || read_u32(view, FIREWALL_ATTRIBUTE_HANDLE, &handle) != 1) return -EINVAL;
    network_lock_acquire();
    int result = firewall_rule_delete(hook, handle);
    network_lock_release();
    return result;
}

static int set_policy(const netlink_request_view_t *view) {
    firewall_hook_t hook;
    uint32_t verdict;
    if (read_hook(view, &hook) < 0 || read_u32(view, FIREWALL_ATTRIBUTE_POLICY, &verdict) != 1 || verdict > FIREWALL_ACCEPT) return -EINVAL;
    network_lock_acquire();
    firewall_set_policy(hook, (uint8_t)verdict);
    network_lock_release();
    return 0;
}

/* ── Dump ────────────────────────────────────────────────────────── */

typedef struct {
    uint32_t port_id, sequence;
    uint16_t family_id;
    uint32_t hook, index;   // index 0 is the chain's policy message, then rule index - 1
    int      done;
} firewall_dump_t;

static void put_u64(netlink_message_t *message, uint16_t type, uint64_t value) { netlink_attribute_put(message, type, &value, sizeof(value)); }

static void put_prefix(netlink_message_t *message, uint16_t type, const ip6_t *address, uint8_t prefix) {
    if (!prefix) return;
    if (ip6_is_v4_mapped(address) && prefix >= IPV4_MAPPED_PREFIX) {
        uint32_t ipv4 = ip6_to_ip4(address);
        netlink_attribute_put(message, type, &ipv4, sizeof(ipv4));
        prefix -= IPV4_MAPPED_PREFIX;
    } else {
        netlink_attribute_put(message, type, address, sizeof(ip6_t));
    }
    netlink_attribute_put_u32(message, (uint16_t)(type + 1), prefix);
}

static void put_ports(netlink_message_t *message, uint16_t type, uint16_t minimum, uint16_t maximum) {
    if (minimum <= maximum) netlink_attribute_put_u32(message, type, (uint32_t)minimum << 16 | maximum);
}

static void put_rule(netlink_message_t *message, const firewall_rule_t *rule) {
    netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_HANDLE, rule->handle);
    netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_VERDICT, rule->verdict);
    if (rule->family) netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_FAMILY, rule->family);
    if (rule->protocol) netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_PROTOCOL, rule->protocol);
    if (rule->interface_index) netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_INTERFACE, rule->interface_index);
    if (rule->states) netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_STATES, rule->states);
    put_prefix(message, FIREWALL_ATTRIBUTE_SOURCE, &rule->source, rule->source_prefix);
    put_prefix(message, FIREWALL_ATTRIBUTE_DESTINATION, &rule->destination, rule->destination_prefix);
    put_ports(message, FIREWALL_ATTRIBUTE_SOURCE_PORTS, rule->source_port_minimum, rule->source_port_maximum);
    put_ports(message, FIREWALL_ATTRIBUTE_DESTINATION_PORTS, rule->destination_port_minimum, rule->destination_port_maximum);
    put_u64(message, FIREWALL_ATTRIBUTE_PACKETS, rule->packets);
    put_u64(message, FIREWALL_ATTRIBUTE_BYTES, rule->bytes);
}

static int entry_build(netlink_message_t *message, const firewall_dump_t *dump) {
    firewall_chain_view_t chain = firewall_chain((firewall_hook_t)dump->hook);
    if (dump->index > chain.count) return 0;
    struct nlmsghdr header = { 0, dump->family_id, NLM_F_MULTI, dump->sequence, dump->port_id };
    struct genlmsghdr *generic = netlink_message_start(message, &header, GENL_HEADER_LENGTH);
    generic->command = dump->index ? FIREWALL_COMMAND_NEW_RULE : FIREWALL_COMMAND_SET_POLICY;
    generic->version = FIREWALL_FAMILY_VERSION;
    netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_HOOK, dump->hook);
    if (dump->index) {
        put_rule(message, &chain.rules[dump->index - 1]);
    } else {
        netlink_attribute_put_u32(message, FIREWALL_ATTRIBUTE_POLICY, chain.policy);
        put_u64(message, FIREWALL_ATTRIBUTE_PACKETS, chain.packets);
        put_u64(message, FIREWALL_ATTRIBUTE_BYTES, chain.bytes);
    }
    netlink_message_finish(message);
    return 1;
}

/* One message: the chain's policy (index 0) or one of its rules; returns 0 past the last rule of the chain. */
static int put_entry(netlink_message_t *message, const firewall_dump_t *dump) {
    network_lock_acquire();
    int built = entry_build(message, dump);
    network_lock_release();
    return built;
}

/* Appends the message built in scratch to the datagram; returns 0 when it does not fit. */
static int append(uint8_t *datagram, uint32_t *used, const netlink_message_t *message) {
    if (message->overflow || *used + message->length > NETLINK_GOOD_SIZE) return 0;
    memory_copy(datagram + *used, message->bytes, message->length);
    *used += message->length;
    return 1;
}

/* Fills one datagram with whole messages; the last one ends with NLMSG_DONE. */
static int dump_next(void *context) {
    firewall_dump_t *dump = context;
    uint8_t *datagram = kmalloc(2 * NETLINK_GOOD_SIZE);
    if (!datagram) return 0;
    uint8_t *scratch = datagram + NETLINK_GOOD_SIZE;
    uint32_t used = 0;
    for (;;) {
        netlink_message_t message = { scratch, 0, NETLINK_GOOD_SIZE, 0 };
        if (dump->hook == FIREWALL_HOOK_COUNT) {
            struct nlmsghdr done = { 0, NLMSG_DONE, NLM_F_MULTI, dump->sequence, dump->port_id };
            netlink_message_start(&message, &done, sizeof(int32_t));
            netlink_message_finish(&message);
            if (append(datagram, &used, &message)) dump->done = 1;
            break;
        }
        if (!put_entry(&message, dump)) { dump->hook++; dump->index = 0; continue; }
        if (!append(datagram, &used, &message)) break;
        dump->index++;
    }
    netlink_socket_unicast(NETLINK_GENERIC, dump->port_id, datagram, used);
    kfree(datagram);
    return !dump->done;
}

static void dump_finish(void *context) { kfree(context); }

static const netlink_dump_operations_t dump_operations = { dump_next, dump_finish };

static int start_dump(const generic_netlink_family_t *family, const struct nlmsghdr *request, const netlink_sender_t *sender) {
    firewall_dump_t *dump = kmalloc(sizeof(firewall_dump_t));
    if (!dump) return -ENOMEM;
    *dump = (firewall_dump_t){ sender->port_id, request->nlmsg_seq, family->id, 0, 0, 0 };
    int result = netlink_socket_dump_start(NETLINK_GENERIC, sender->port_id, &dump_operations, dump);
    return result < 0 ? result : 1;
}

static int firewall_receive(generic_netlink_family_t *family, const struct nlmsghdr *request, const netlink_sender_t *sender) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + GENL_HEADER_LENGTH) return -EINVAL;
    const struct genlmsghdr *generic = (const struct genlmsghdr *)(request + 1);
    netlink_request_view_t view = { request, GENL_HEADER_LENGTH };
    if (generic->command == FIREWALL_COMMAND_GET) return start_dump(family, request, sender);
    if (!sender->privileged) return -EPERM;
    switch (generic->command) {
    case FIREWALL_COMMAND_NEW_RULE:    return new_rule(&view);
    case FIREWALL_COMMAND_DELETE_RULE: return delete_rule(&view);
    case FIREWALL_COMMAND_SET_POLICY:  return set_policy(&view);
    default:                           return -EOPNOTSUPP;
    }
}

static const generic_netlink_operation_t firewall_operations[] = {
    { FIREWALL_COMMAND_GET, GENL_CMD_CAP_DUMP },
    { FIREWALL_COMMAND_NEW_RULE, GENL_CMD_CAP_DO },
    { FIREWALL_COMMAND_DELETE_RULE, GENL_CMD_CAP_DO },
    { FIREWALL_COMMAND_SET_POLICY, GENL_CMD_CAP_DO },
};

static generic_netlink_family_t firewall_family = {
    .name = "ocarina_fw", .version = FIREWALL_FAMILY_VERSION, .header_size = 0, .maximum_attribute = FIREWALL_ATTRIBUTE_MAXIMUM,
    .operations = firewall_operations, .operation_count = sizeof(firewall_operations) / sizeof(firewall_operations[0]),
    .receive = firewall_receive,
};

void firewall_netlink_register(void) {
    if (!firewall_family.id) generic_netlink_register(&firewall_family);
}
