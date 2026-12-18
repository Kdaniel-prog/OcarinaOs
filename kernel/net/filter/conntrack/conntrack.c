/* kernel/net/filter/conntrack/conntrack.c — connection tracking: a keyed 5-tuple hash with one node per direction, Linux timeouts (see docs/kernel/network-stack.md, "Packet filter"). */
#include "conntrack.h"
#include "net/ipv4/icmp/icmp.h"
#include "net/ipv6/icmpv6/icmpv6.h"
#include "net/core/network_timer.h"
#include "mm/heap/heap.h"

#define CONNTRACK_BUCKETS        512
#define CONNTRACK_LIMIT          8192
#define SECONDS                  1000ULL
/* Linux nf_conntrack defaults (net/netfilter/nf_conntrack_proto_*.c). */
#define TIMEOUT_TCP_SYN_SENT     (120 * SECONDS)
#define TIMEOUT_TCP_SYN_RECEIVED (60 * SECONDS)
#define TIMEOUT_TCP_ESTABLISHED  (432000 * SECONDS)
#define TIMEOUT_TCP_CLOSING      (120 * SECONDS)
#define TIMEOUT_TCP_CLOSE        (10 * SECONDS)
#define TIMEOUT_UDP              (30 * SECONDS)
#define TIMEOUT_UDP_STREAM       (120 * SECONDS)
#define TIMEOUT_ICMP             (30 * SECONDS)
#define TIMEOUT_GENERIC          (600 * SECONDS)
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_ACK 0x10
/* Entry flags; TCP progress is a set of seen events, so a loopback packet checked at two hooks counts once. */
#define SEEN_REPLY        0x01
#define SEEN_SYN          0x02
#define SEEN_SYN_ACK      0x04
#define SEEN_ESTABLISHED  0x08
#define SEEN_FIN_ORIGINAL 0x10
#define SEEN_FIN_REPLY    0x20
#define SEEN_RESET        0x40

typedef struct conntrack_node {
    struct conntrack_node *next;
    conntrack_tuple_t      tuple;
    uint8_t                direction;   // 0 original, 1 reply
} conntrack_node_t;

struct conntrack_entry {
    conntrack_node_t nodes[2];
    uint8_t          flags;
    uint64_t         expires, deadline;   // deadline: when the timer fires; expires may be later
    network_timer_t  timer;
};

static slab_cache_t entry_cache = SLAB_CACHE(conntrack_entry_t);
static conntrack_node_t *buckets[CONNTRACK_BUCKETS];
static uint32_t entry_count;

static uint32_t bucket_of(const conntrack_tuple_t *tuple) {
    return (uint32_t)(network_keyed_hash(tuple, sizeof(*tuple)) % CONNTRACK_BUCKETS);
}

static conntrack_tuple_t reversed(const conntrack_tuple_t *tuple) {
    return (conntrack_tuple_t){ tuple->destination, tuple->source, tuple->destination_port, tuple->source_port, tuple->protocol };
}

static conntrack_node_t *find(const conntrack_tuple_t *tuple) {
    for (conntrack_node_t *node = buckets[bucket_of(tuple)]; node; node = node->next)
        if (memory_compare(&node->tuple, tuple, sizeof(*tuple)) == 0) return node;
    return NULL;
}

static conntrack_entry_t *entry_of(conntrack_node_t *node) { return NETWORK_CONTAINER(node - node->direction, conntrack_entry_t, nodes); }

static void node_unlink(conntrack_node_t *node) {
    conntrack_node_t **link = &buckets[bucket_of(&node->tuple)];
    while (*link != node) link = &(*link)->next;
    *link = node->next;
}

static void entry_expired(network_timer_t *timer) {
    conntrack_entry_t *entry = NETWORK_CONTAINER(timer, conntrack_entry_t, timer);
    uint64_t now = network_milliseconds();
    if (entry->expires > now) {   // traffic moved the expiry: sleep again instead of re-arming on every packet
        entry->deadline = entry->expires;
        network_timer_arm(timer, entry->expires);
        return;
    }
    node_unlink(&entry->nodes[0]);
    node_unlink(&entry->nodes[1]);
    entry_count--;
    kfree(entry);
}

/* ── Classification ──────────────────────────────────────────────── */

static uint16_t read_port(const uint8_t *bytes) { return (uint16_t)(bytes[0] << 8 | bytes[1]); }

static int is_icmp(uint8_t protocol) { return protocol == IP_PROTOCOL_ICMP || protocol == IP_PROTOCOL_ICMPV6; }

static int icmp_error_type(uint8_t protocol, uint8_t type) {
    if (protocol == IP_PROTOCOL_ICMPV6) return type >= ICMPV6_DESTINATION_UNREACHABLE && type <= ICMPV6_PARAMETER_PROBLEM;
    return type == ICMP_DESTINATION_UNREACHABLE || type == ICMP_TIME_EXCEEDED || type == ICMP_PARAMETER_PROBLEM;
}

/* Ports of a transport header (the echo identifier for ICMP); 0 when the header is cut short. */
static int read_ports(conntrack_tuple_t *tuple, const uint8_t *transport, uint32_t length) {
    if (is_icmp(tuple->protocol)) {
        if (length < 8) return 0;
        tuple->source_port = tuple->destination_port = read_port(transport + 4);
        return 1;
    }
    if (tuple->protocol != IP_PROTOCOL_TCP && tuple->protocol != IP_PROTOCOL_UDP) return 1;
    if (length < 4) return 0;
    tuple->source_port = read_port(transport);
    tuple->destination_port = read_port(transport + 2);
    return 1;
}

/* The tuple of the datagram an ICMP error quotes (RFC 792, RFC 4443 2.4: its IP header and at least 8 bytes). */
static int quoted_tuple(const firewall_packet_t *packet, conntrack_tuple_t *tuple) {
    const uint8_t *quoted = packet->payload + 8;
    uint32_t length = packet->length - 8, header_length;
    memory_set(tuple, 0, sizeof(*tuple));
    if (packet->protocol == IP_PROTOCOL_ICMP) {
        if (length < IPV4_HEADER_LENGTH) return 0;
        header_length = (uint32_t)(quoted[0] & 0xF) * 4;
        uint32_t source, destination;
        memory_copy(&source, quoted + 12, 4);
        memory_copy(&destination, quoted + 16, 4);
        tuple->source = ip6_from_ip4(source);
        tuple->destination = ip6_from_ip4(destination);
        tuple->protocol = quoted[9];
    } else {
        header_length = IPV6_HEADER_LENGTH;
        if (length < header_length) return 0;
        memory_copy(&tuple->source, quoted + 8, sizeof(ip6_t));
        memory_copy(&tuple->destination, quoted + 24, sizeof(ip6_t));
        tuple->protocol = quoted[6];
    }
    return length >= header_length && read_ports(tuple, quoted + header_length, length - header_length);
}

static uint8_t classify(const firewall_packet_t *packet, conntrack_packet_t *tracked) {
    conntrack_tuple_t *tuple = &tracked->tuple;
    memory_set(tuple, 0, sizeof(*tuple));
    tuple->source = packet->source;
    tuple->destination = packet->destination;
    tuple->protocol = packet->protocol;
    if (!packet->payload) return CONNTRACK_KIND_UNTRACKED;
    if (!read_ports(tuple, packet->payload, packet->length)) return CONNTRACK_KIND_UNTRACKED;
    if (packet->protocol == IP_PROTOCOL_TCP && packet->length >= 14) tracked->tcp_flags = packet->payload[13];
    if (!is_icmp(packet->protocol)) return CONNTRACK_KIND_TRACKED;
    uint8_t type = packet->payload[0];
    int ipv6 = packet->protocol == IP_PROTOCOL_ICMPV6;
    if (type == (ipv6 ? ICMPV6_ECHO_REQUEST : ICMP_ECHO_REQUEST)) return CONNTRACK_KIND_TRACKED;
    if (type == (ipv6 ? ICMPV6_ECHO_REPLY : ICMP_ECHO_REPLY)) return CONNTRACK_KIND_ANSWER;
    if (icmp_error_type(packet->protocol, type)) return quoted_tuple(packet, tuple) ? CONNTRACK_KIND_ERROR : CONNTRACK_KIND_UNTRACKED;
    return CONNTRACK_KIND_UNTRACKED;
}

uint32_t conntrack_lookup(const firewall_packet_t *packet, conntrack_packet_t *tracked) {
    tracked->tcp_flags = 0;
    tracked->entry = NULL;
    tracked->reply = 0;
    tracked->kind = classify(packet, tracked);
    if (tracked->kind == CONNTRACK_KIND_UNTRACKED) return CONNTRACK_STATE_UNTRACKED;
    conntrack_node_t *node = find(&tracked->tuple);
    if (!node) return tracked->kind == CONNTRACK_KIND_TRACKED ? CONNTRACK_STATE_NEW : CONNTRACK_STATE_INVALID;
    if (tracked->kind == CONNTRACK_KIND_ERROR) return CONNTRACK_STATE_RELATED;
    tracked->entry = entry_of(node);
    tracked->reply = node->direction;
    if (tracked->reply || (tracked->entry->flags & SEEN_REPLY)) return CONNTRACK_STATE_ESTABLISHED;
    return CONNTRACK_STATE_NEW;
}

/* ── Entries ─────────────────────────────────────────────────────── */

static void record_tcp(conntrack_entry_t *entry, uint8_t flags, int reply) {
    if (flags & TCP_RST) entry->flags |= SEEN_RESET;
    if ((flags & (TCP_SYN | TCP_ACK)) == TCP_SYN && !reply) entry->flags |= SEEN_SYN;
    if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) && reply) entry->flags |= SEEN_SYN_ACK;
    if ((flags & (TCP_SYN | TCP_ACK)) == TCP_ACK && !reply && (entry->flags & SEEN_SYN_ACK)) entry->flags |= SEEN_ESTABLISHED;
    if (!(entry->flags & SEEN_SYN) && (entry->flags & SEEN_REPLY)) entry->flags |= SEEN_ESTABLISHED;   // picked up mid-stream
    if (flags & TCP_FIN) entry->flags |= reply ? SEEN_FIN_REPLY : SEEN_FIN_ORIGINAL;
}

static uint64_t tcp_timeout(uint8_t flags) {
    if (flags & SEEN_RESET) return TIMEOUT_TCP_CLOSE;
    if (flags & (SEEN_FIN_ORIGINAL | SEEN_FIN_REPLY)) return TIMEOUT_TCP_CLOSING;
    if (flags & SEEN_ESTABLISHED) return TIMEOUT_TCP_ESTABLISHED;
    return flags & SEEN_SYN_ACK ? TIMEOUT_TCP_SYN_RECEIVED : TIMEOUT_TCP_SYN_SENT;
}

static uint64_t timeout_of(const conntrack_entry_t *entry) {
    switch (entry->nodes[0].tuple.protocol) {
    case IP_PROTOCOL_TCP:    return tcp_timeout(entry->flags);
    case IP_PROTOCOL_UDP:    return entry->flags & SEEN_REPLY ? TIMEOUT_UDP_STREAM : TIMEOUT_UDP;
    case IP_PROTOCOL_ICMP:
    case IP_PROTOCOL_ICMPV6: return TIMEOUT_ICMP;
    default:                 return TIMEOUT_GENERIC;
    }
}

static conntrack_entry_t *entry_create(const conntrack_tuple_t *tuple) {
    if (entry_count >= CONNTRACK_LIMIT) return NULL;
    conntrack_entry_t *entry = slab_cache_allocate(&entry_cache, MEMORY_TAG_CONNECTION_TRACKING);
    if (!entry) return NULL;
    memory_set(entry, 0, sizeof(*entry));
    entry->nodes[0].tuple = *tuple;
    entry->nodes[1].tuple = reversed(tuple);
    entry->nodes[1].direction = 1;
    for (int direction = 0; direction < 2; direction++) {
        conntrack_node_t **bucket = &buckets[bucket_of(&entry->nodes[direction].tuple)];
        entry->nodes[direction].next = *bucket;
        *bucket = &entry->nodes[direction];
    }
    network_timer_initialize(&entry->timer, entry_expired);
    entry_count++;
    return entry;
}

void conntrack_confirm(conntrack_packet_t *tracked) {
    if (tracked->kind != CONNTRACK_KIND_TRACKED && tracked->kind != CONNTRACK_KIND_ANSWER) return;
    conntrack_entry_t *entry = tracked->entry;
    if (!entry) {
        if (tracked->kind != CONNTRACK_KIND_TRACKED || (tracked->tcp_flags & TCP_RST)) return;   // a reset starts nothing
        entry = entry_create(&tracked->tuple);
        if (!entry) return;
    }
    if (tracked->reply) entry->flags |= SEEN_REPLY;
    if (entry->nodes[0].tuple.protocol == IP_PROTOCOL_TCP) record_tcp(entry, tracked->tcp_flags, tracked->reply);
    entry->expires = network_milliseconds() + timeout_of(entry);
    if (!entry->deadline || entry->expires < entry->deadline) {   // first packet, or a shorter timeout (FIN, RST)
        entry->deadline = entry->expires;
        network_timer_arm(&entry->timer, entry->expires);
    }
}
