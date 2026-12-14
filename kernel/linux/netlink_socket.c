/* kernel/linux/netlink_socket.c — AF_NETLINK sockets: NETLINK_ROUTE dumps and notifications, uevent and generic netlink sockets (see docs/linux-abi.md, "Netlink"). */
#include "inet_socket.h"
#include "core/network_interface.h"
#include "core/route.h"
#include "../../kernel/mm/heap.h"

/* Linux values (linux/netlink.h, linux/rtnetlink.h, linux/if_link.h, linux/if_addr.h, linux/genetlink.h). */
#define NETLINK_ROUTE           0
#define NETLINK_KOBJECT_UEVENT  15
#define NETLINK_KOBJECT_UEVENT_GROUP 1   /* Linux sends kernel uevents to group 1 only */
#define NETLINK_GENERIC         16
#define SOL_NETLINK             270
#define NETLINK_ADD_MEMBERSHIP  1
#define NETLINK_DROP_MEMBERSHIP 2
#define NETLINK_PKTINFO         3
#define NETLINK_BROADCAST_ERROR 4
#define NETLINK_NO_ENOBUFS      5
#define NETLINK_LISTEN_ALL_NSID 8
#define NETLINK_LIST_MEMBERSHIPS 9
#define NETLINK_CAP_ACK         10
#define NETLINK_EXT_ACK         11
#define NETLINK_GET_STRICT_CHK  12
#define NLMSG_ERROR             2
#define NLMSG_DONE              3
#define NLMSG_MIN_TYPE          0x10
#define NLM_F_REQUEST           0x01
#define NLM_F_MULTI             0x02
#define NLM_F_ACK               0x04
#define NLM_F_DUMP              0x300
#define NLM_F_CAPPED            0x100
#define RTM_NEWLINK             16
#define RTM_GETLINK             18
#define RTM_NEWADDR             20
#define RTM_DELADDR             21
#define RTM_GETADDR             22
#define RTM_NEWROUTE            24
#define RTM_GETROUTE            26
#define RTNLGRP_LINK            1
#define RTNLGRP_IPV4_IFADDR     5
#define IFLA_ADDRESS            1
#define IFLA_BROADCAST          2
#define IFLA_IFNAME             3
#define IFLA_MTU                4
#define IFLA_STATS              7
#define IFLA_TXQLEN             13
#define IFLA_OPERSTATE          16
#define IFLA_LINKMODE           17
#define IFLA_STATS64            23
#define IFLA_CARRIER            33
#define IF_OPER_UNKNOWN         0
#define IF_OPER_DOWN            2
#define IF_OPER_UP              6
#define IFA_ADDRESS             1
#define IFA_LOCAL               2
#define IFA_LABEL               3
#define IFA_BROADCAST           4
#define IFA_CACHEINFO           6
#define IFA_FLAGS               8
#define RTA_DST                 1
#define RTA_OIF                 4
#define RTA_GATEWAY             5
#define RTA_PRIORITY            6
#define RTA_PREFSRC             7
#define RTA_TABLE               15
#define RT_TABLE_MAIN           254
#define RT_TABLE_LOCAL          255
#define RT_SCOPE_HOST           254
#define RTN_UNICAST             1
#define RTN_LOCAL               2
#define GENL_ID_CTRL            16
#define INFINITY_LIFE_TIME      0xFFFFFFFFu
#define AF_INET6_FAMILY         10

#define NETLINK_GOOD_SIZE       3776     /* Linux NLMSG_GOODSIZE with 4 KiB pages: one reply datagram */
#define NETLINK_MESSAGE_MAXIMUM 1024     /* longest message built here (a link with both statistics blocks) */
#define NETLINK_BUFFER_DEFAULT  212992   /* net.core.rmem_default and wmem_default */
#define NETLINK_GROUP_LIMIT     64
#define NETLINK_PORT_BUCKETS    64
#define NETLINK_FIRST_ROVER     (-4096)  /* Linux netlink_autobind: negative port ids for a process's later sockets */

struct sockaddr_nl { uint16_t nl_family; uint16_t nl_pad; uint32_t nl_pid; uint32_t nl_groups; };
struct nlmsghdr { uint32_t nlmsg_len; uint16_t nlmsg_type; uint16_t nlmsg_flags; uint32_t nlmsg_seq; uint32_t nlmsg_pid; };
struct nlattr { uint16_t nla_len; uint16_t nla_type; };
struct ifinfomsg { uint8_t ifi_family; uint8_t pad; uint16_t ifi_type; int32_t ifi_index; uint32_t ifi_flags; uint32_t ifi_change; };
struct ifaddrmsg { uint8_t ifa_family; uint8_t ifa_prefixlen; uint8_t ifa_flags; uint8_t ifa_scope; uint32_t ifa_index; };
struct ifa_cacheinfo { uint32_t ifa_prefered; uint32_t ifa_valid; uint32_t cstamp; uint32_t tstamp; };
struct rtmsg {
    uint8_t rtm_family, rtm_dst_len, rtm_src_len, rtm_tos, rtm_table, rtm_protocol, rtm_scope, rtm_type;
    uint32_t rtm_flags;
};

#define NLMSG_ALIGN(length) (((length) + 3u) & ~3u)

typedef struct netlink_socket {
    socket_common_t        common;
    uint32_t               port_id;          /* 0 until bound */
    uint64_t               groups;           /* bit n-1 = multicast group n */
    uint32_t               peer_port_id;     /* connect(): default destination */
    uint32_t               options;          /* bit per NETLINK_* flag option */
    inet_options_t         socket_options;   /* SOL_SOCKET options, shared with AF_INET */
    int                    overrun;          /* a datagram was dropped: the next receive reports ENOBUFS */
    network_packet_queue_t receive_queue;    /* one datagram per packet; source_address = sender port, destination_address = group */
    struct netlink_socket *next_in_bucket;
    struct netlink_socket *next_listener;
} netlink_socket_t;

static netlink_socket_t *port_buckets[NETLINK_PORT_BUCKETS];
static netlink_socket_t *listeners;          /* sockets with at least one group */
static int32_t next_rover = NETLINK_FIRST_ROVER;

/* ── Ports and groups ────────────────────────────────────────────────── */

static netlink_socket_t **bucket_of(uint32_t port_id) { return &port_buckets[port_id % NETLINK_PORT_BUCKETS]; }

static netlink_socket_t *port_find(int protocol, uint32_t port_id) {
    for (netlink_socket_t *socket = *bucket_of(port_id); socket; socket = socket->next_in_bucket)
        if (socket->port_id == port_id && socket->common.protocol == protocol) return socket;
    return NULL;
}

static int port_insert(netlink_socket_t *socket, uint32_t port_id) {
    if (port_find(socket->common.protocol, port_id)) return -EADDRINUSE;
    socket->port_id = port_id;
    socket->next_in_bucket = *bucket_of(port_id);
    *bucket_of(port_id) = socket;
    return 0;
}

static void port_remove(netlink_socket_t *socket) {
    for (netlink_socket_t **link = bucket_of(socket->port_id); *link; link = &(*link)->next_in_bucket)
        if (*link == socket) { *link = socket->next_in_bucket; return; }
}

/* Linux netlink_autobind: the process id first, then negative ids counting down. */
static int port_autobind(netlink_socket_t *socket) {
    if (socket->port_id) return 0;
    if (port_insert(socket, (uint32_t)linux_pid(linux_current_process())) == 0) return 0;
    for (int attempt = 0; attempt < NETLINK_PORT_BUCKETS * 4; attempt++) {
        if (next_rover > NETLINK_FIRST_ROVER) next_rover = NETLINK_FIRST_ROVER;
        if (port_insert(socket, (uint32_t)next_rover--) == 0) return 0;
    }
    return -EADDRINUSE;
}

static void groups_set(netlink_socket_t *socket, uint64_t groups) {
    int was_listening = socket->groups != 0;
    socket->groups = groups;
    if (!was_listening && groups) {
        socket->next_listener = listeners;
        listeners = socket;
    } else if (was_listening && !groups) {
        for (netlink_socket_t **link = &listeners; *link; link = &(*link)->next_listener)
            if (*link == socket) { *link = socket->next_listener; break; }
    }
}

static int group_limit(int protocol) { return protocol == NETLINK_KOBJECT_UEVENT ? 1 : NETLINK_GROUP_LIMIT; }

/* ── Datagram queues ─────────────────────────────────────────────────── */

typedef struct {
    uint32_t sender_port;
    uint32_t group;
} netlink_origin_t;

static int readable(open_file_t *file) {
    netlink_socket_t *socket = file->private_data;
    return socket->receive_queue.head != NULL || socket->overrun;
}

/* Queues a copy of the datagram; a full receive buffer drops it and reports ENOBUFS later, as Linux does. */
static void deliver(netlink_socket_t *socket, const uint8_t *data, uint32_t length, const netlink_origin_t *origin) {
    if (socket->receive_queue.bytes + length > socket->socket_options.receive_buffer) {
        if (!(socket->options & (1u << NETLINK_NO_ENOBUFS))) socket->overrun = 1;
        linux_wait_queue_wake(&socket->common.queue, LINUX_WAKE_ALL);
        return;
    }
    network_packet_t *packet = network_packet_allocate(0, length);
    if (!packet) { socket->overrun = 1; return; }
    memory_copy(packet->data, data, length);
    packet->source_address = origin->sender_port;
    packet->destination_address = origin->group;
    network_packet_queue_append(&socket->receive_queue, packet);
    linux_wait_queue_wake(&socket->common.queue, LINUX_WAKE_ALL);
}

static void broadcast(int protocol, const uint8_t *data, uint32_t length, const netlink_origin_t *origin) {
    uint64_t bit = 1ull << (origin->group - 1);
    for (netlink_socket_t *socket = listeners; socket; socket = socket->next_listener)
        if (socket->common.protocol == protocol && (socket->groups & bit)) deliver(socket, data, length, origin);
}

void netlink_kobject_uevent_broadcast(const void *message, uint32_t length) {
    netlink_origin_t origin = { 0, NETLINK_KOBJECT_UEVENT_GROUP };
    broadcast(NETLINK_KOBJECT_UEVENT, message, length, &origin);
}

/* ── Message building ────────────────────────────────────────────────── */

typedef struct {
    uint8_t  bytes[NETLINK_MESSAGE_MAXIMUM];
    uint32_t length;
} netlink_message_t;

/* Starts a message with its header and a zeroed family header; returns the family header. */
static void *message_start(netlink_message_t *message, const struct nlmsghdr *header, uint32_t family_length) {
    memory_set(message->bytes, 0, sizeof(struct nlmsghdr) + NLMSG_ALIGN(family_length));
    memory_copy(message->bytes, header, sizeof(*header));
    message->length = sizeof(struct nlmsghdr) + NLMSG_ALIGN(family_length);
    return message->bytes + sizeof(struct nlmsghdr);
}

static void attribute_put(netlink_message_t *message, uint16_t type, const void *data, uint32_t length) {
    struct nlattr attribute = { (uint16_t)(sizeof(struct nlattr) + length), type };
    uint32_t total = NLMSG_ALIGN(sizeof(attribute) + length);
    memory_set(message->bytes + message->length, 0, total);
    memory_copy(message->bytes + message->length, &attribute, sizeof(attribute));
    memory_copy(message->bytes + message->length + sizeof(attribute), data, length);
    message->length += total;
}

static void attribute_put_u32(netlink_message_t *message, uint16_t type, uint32_t value) { attribute_put(message, type, &value, 4); }
static void attribute_put_u8(netlink_message_t *message, uint16_t type, uint8_t value) { attribute_put(message, type, &value, 1); }

static void message_finish(netlink_message_t *message) {
    uint32_t length = message->length;
    memory_copy(message->bytes, &length, sizeof(length));
}

/* Collects reply messages into datagrams of at most NETLINK_GOOD_SIZE bytes for one socket. */
typedef struct {
    netlink_socket_t *socket;
    uint8_t          *datagram;
    uint32_t          length;
} netlink_reply_t;

static void reply_flush(netlink_reply_t *reply) {
    if (!reply->length) return;
    netlink_origin_t origin = { 0, 0 };
    deliver(reply->socket, reply->datagram, reply->length, &origin);
    reply->length = 0;
}

static void reply_append(netlink_reply_t *reply, netlink_message_t *message) {
    message_finish(message);
    if (reply->length + message->length > NETLINK_GOOD_SIZE) reply_flush(reply);
    memory_copy(reply->datagram + reply->length, message->bytes, message->length);
    reply->length += message->length;
}

/* NLMSG_ERROR: error 0 is an ACK; errors echo the request unless NETLINK_CAP_ACK is set (Linux netlink_ack). */
static void reply_error(netlink_reply_t *reply, const struct nlmsghdr *request, int error) {
    int capped = !error || (reply->socket->options & (1u << NETLINK_CAP_ACK));
    uint32_t echoed = capped ? sizeof(*request) : request->nlmsg_len;
    if (sizeof(struct nlmsghdr) + sizeof(int32_t) + echoed > NETLINK_MESSAGE_MAXIMUM) { capped = 1; echoed = sizeof(*request); }
    struct nlmsghdr header = { 0, NLMSG_ERROR, capped ? NLM_F_CAPPED : 0, request->nlmsg_seq, reply->socket->port_id };
    netlink_message_t message;
    uint8_t *body = message_start(&message, &header, sizeof(int32_t) + echoed);
    memory_copy(body, &error, sizeof(int32_t));
    memory_copy(body + sizeof(int32_t), request, echoed);
    reply_append(reply, &message);
}

static void reply_done(netlink_reply_t *reply, const struct nlmsghdr *request) {
    struct nlmsghdr header = { 0, NLMSG_DONE, NLM_F_MULTI, request->nlmsg_seq, reply->socket->port_id };
    netlink_message_t message;
    message_start(&message, &header, sizeof(int32_t));
    reply_append(reply, &message);
}

/* ── NETLINK_ROUTE messages (Linux rtnl_fill_ifinfo, inet_fill_ifaddr, fib_dump_info) ── */

static void link_statistics_put(netlink_message_t *message, const network_interface_t *interface) {
    uint64_t values[25] = { 0 };   /* struct rtnl_link_stats64 in the UAPI field order */
    values[0] = interface->statistics.receive_packets;
    values[1] = interface->statistics.transmit_packets;
    values[2] = interface->statistics.receive_bytes;
    values[3] = interface->statistics.transmit_bytes;
    values[4] = interface->statistics.receive_errors;
    values[5] = interface->statistics.transmit_errors;
    values[6] = interface->statistics.receive_dropped;
    values[7] = interface->statistics.transmit_dropped;
    uint32_t narrow[24];           /* struct rtnl_link_stats */
    for (int index = 0; index < 24; index++) narrow[index] = (uint32_t)values[index];
    attribute_put(message, IFLA_STATS64, values, sizeof(values));
    attribute_put(message, IFLA_STATS, narrow, sizeof(narrow));
}

static void link_message(netlink_message_t *message, const network_interface_t *interface, const struct nlmsghdr *header) {
    struct ifinfomsg *information = message_start(message, header, sizeof(struct ifinfomsg));
    int loopback = interface->hardware_type == ARPHRD_LOOPBACK;
    information->ifi_type = interface->hardware_type;
    information->ifi_index = interface->index;
    information->ifi_flags = network_interface_flags(interface);
    attribute_put(message, IFLA_IFNAME, interface->name, (uint32_t)string_length(interface->name) + 1);
    attribute_put_u32(message, IFLA_TXQLEN, TRANSMIT_QUEUE_LENGTH);
    attribute_put_u8(message, IFLA_OPERSTATE, loopback ? IF_OPER_UNKNOWN : network_interface_is_running(interface) ? IF_OPER_UP : IF_OPER_DOWN);
    attribute_put_u8(message, IFLA_LINKMODE, 0);
    attribute_put_u32(message, IFLA_MTU, interface->mtu);
    attribute_put_u8(message, IFLA_CARRIER, (uint8_t)(interface->link.up != 0));
    static const uint8_t ethernet_broadcast[MAC_ADDRESS_LENGTH] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    static const uint8_t zero[MAC_ADDRESS_LENGTH];
    attribute_put(message, IFLA_ADDRESS, interface->mac_address, MAC_ADDRESS_LENGTH);
    attribute_put(message, IFLA_BROADCAST, loopback ? zero : ethernet_broadcast, MAC_ADDRESS_LENGTH);
    link_statistics_put(message, interface);
}

static uint32_t lifetime_left(uint64_t deadline, uint64_t now) {
    if (!deadline) return INFINITY_LIFE_TIME;
    return deadline > now ? (uint32_t)((deadline - now) / 1000) : 0;
}

static void address_message(netlink_message_t *message, const network_interface_t *interface, const struct nlmsghdr *header) {
    const network_address_t *ipv4 = &interface->ipv4;
    struct ifaddrmsg *information = message_start(message, header, sizeof(struct ifaddrmsg));
    information->ifa_family = AF_INET;
    information->ifa_prefixlen = ipv4->prefix_length;
    information->ifa_flags = (uint8_t)ipv4->flags;
    information->ifa_scope = ipv4->scope;
    information->ifa_index = (uint32_t)interface->index;
    attribute_put(message, IFA_ADDRESS, &ipv4->address, sizeof(ip4_t));
    attribute_put(message, IFA_LOCAL, &ipv4->address, sizeof(ip4_t));
    if (ipv4->broadcast) attribute_put(message, IFA_BROADCAST, &ipv4->broadcast, sizeof(ip4_t));
    attribute_put(message, IFA_LABEL, interface->name, (uint32_t)string_length(interface->name) + 1);
    attribute_put_u32(message, IFA_FLAGS, ipv4->flags);
    uint64_t now = network_milliseconds();
    struct ifa_cacheinfo cache = {
        lifetime_left(ipv4->preferred_until, now), lifetime_left(ipv4->valid_until, now),
        (uint32_t)(ipv4->created / 10), (uint32_t)(ipv4->updated / 10),   // hundredths of a second since boot
    };
    attribute_put(message, IFA_CACHEINFO, &cache, sizeof(cache));
}

static void route_message(netlink_message_t *message, const route_t *route, const struct nlmsghdr *header) {
    struct rtmsg *information = message_start(message, header, sizeof(struct rtmsg));
    int local = route->scope == RT_SCOPE_HOST;
    information->rtm_family = AF_INET;
    information->rtm_dst_len = route->prefix_length;
    information->rtm_table = local ? RT_TABLE_LOCAL : RT_TABLE_MAIN;
    information->rtm_protocol = route->protocol;
    information->rtm_scope = route->scope;
    information->rtm_type = local ? RTN_LOCAL : RTN_UNICAST;
    attribute_put_u32(message, RTA_TABLE, information->rtm_table);
    if (route->prefix_length) attribute_put(message, RTA_DST, &route->destination, sizeof(ip4_t));
    if (route->metric) attribute_put_u32(message, RTA_PRIORITY, route->metric);
    if (route->preferred_source) attribute_put(message, RTA_PREFSRC, &route->preferred_source, sizeof(ip4_t));
    if (route->gateway) attribute_put(message, RTA_GATEWAY, &route->gateway, sizeof(ip4_t));
    attribute_put_u32(message, RTA_OIF, (uint32_t)route->interface_index);
}

/* ── NETLINK_ROUTE requests ──────────────────────────────────────────── */

static const struct nlattr *attribute_find(const struct nlmsghdr *request, uint32_t family_length, uint16_t type) {
    uint32_t offset = sizeof(struct nlmsghdr) + NLMSG_ALIGN(family_length);
    while (offset + sizeof(struct nlattr) <= request->nlmsg_len) {
        const struct nlattr *attribute = (const struct nlattr *)((const uint8_t *)request + offset);
        if (attribute->nla_len < sizeof(struct nlattr) || offset + attribute->nla_len > request->nlmsg_len) return NULL;
        if ((attribute->nla_type & 0x3FFF) == type) return attribute;
        offset += NLMSG_ALIGN(attribute->nla_len);
    }
    return NULL;
}

/* RTM_GETLINK without NLM_F_DUMP: one interface by index or IFLA_IFNAME. */
static int link_get(netlink_reply_t *reply, const struct nlmsghdr *request) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct ifinfomsg)) return -EINVAL;
    const struct ifinfomsg *query = (const struct ifinfomsg *)(request + 1);
    network_interface_t *interface = query->ifi_index > 0 ? network_interface_find(query->ifi_index) : NULL;
    const struct nlattr *name = attribute_find(request, sizeof(struct ifinfomsg), IFLA_IFNAME);
    if (!interface && name) {
        char text[NETWORK_INTERFACE_NAME_LENGTH] = { 0 };
        uint32_t length = name->nla_len - sizeof(struct nlattr);
        memory_copy(text, name + 1, length < sizeof(text) - 1 ? length : sizeof(text) - 1);
        interface = network_interface_find_by_name(text);
    }
    if (!interface) return -ENODEV;
    struct nlmsghdr header = { 0, RTM_NEWLINK, 0, request->nlmsg_seq, reply->socket->port_id };
    netlink_message_t message;
    link_message(&message, interface, &header);
    reply_append(reply, &message);
    return 0;
}

/* Linux rtnetlink dispatches dumps by family: IPv6 has its own (empty here) handler, every other family dumps IPv4. */
static int dump_skips_ipv4(const struct nlmsghdr *request) {
    const uint8_t *family = (const uint8_t *)(request + 1);
    return request->nlmsg_type != RTM_GETLINK && request->nlmsg_len > sizeof(*request) && *family == AF_INET6_FAMILY;
}

static void route_dump(netlink_reply_t *reply, const struct nlmsghdr *request) {
    struct nlmsghdr header = { 0, 0, NLM_F_MULTI, request->nlmsg_seq, reply->socket->port_id };
    netlink_message_t message;
    if (dump_skips_ipv4(request)) { reply_done(reply, request); return; }
    for (int position = 0; position < network_interface_count(); position++) {
        network_interface_t *interface = network_interface_at(position);
        if (request->nlmsg_type == RTM_GETLINK) {
            header.nlmsg_type = RTM_NEWLINK;
            link_message(&message, interface, &header);
            reply_append(reply, &message);
        } else if (request->nlmsg_type == RTM_GETADDR && interface->has_address) {
            header.nlmsg_type = RTM_NEWADDR;
            address_message(&message, interface, &header);
            reply_append(reply, &message);
        }
    }
    if (request->nlmsg_type == RTM_GETROUTE) {
        header.nlmsg_type = RTM_NEWROUTE;
        for (int position = 0; position < route_count(); position++) {
            route_message(&message, route_at(position), &header);
            reply_append(reply, &message);
        }
    }
    reply_done(reply, request);
}

/* Returns 0 (an ACK follows when asked for), 1 when the dump already answered, or a negative errno. */
static int route_request(netlink_reply_t *reply, const struct nlmsghdr *request) {
    int dump = (request->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    switch (request->nlmsg_type) {
    case RTM_GETLINK:
        if (!dump) return link_get(reply, request);
        route_dump(reply, request);
        return 1;
    case RTM_GETADDR:
    case RTM_GETROUTE:
        if (!dump) return -EOPNOTSUPP;
        route_dump(reply, request);
        return 1;
    default:
        return -EOPNOTSUPP;
    }
}

/* Without the Linux driver layer there are no generic netlink families: nlctrl finds none. */
static int generic_request(const struct nlmsghdr *request) {
    return request->nlmsg_type == GENL_ID_CTRL ? -ENOENT : -EOPNOTSUPP;
}

/* Linux netlink_rcv_skb: requests are handled one by one; non-requests and control types only get an ACK. */
static void kernel_receive(netlink_socket_t *socket, const uint8_t *data, uint32_t length) {
    uint8_t *datagram = kmalloc(NETLINK_GOOD_SIZE);
    if (!datagram) return;
    netlink_reply_t reply = { socket, datagram, 0 };
    uint32_t offset = 0;
    while (offset + sizeof(struct nlmsghdr) <= length) {
        const struct nlmsghdr *request = (const struct nlmsghdr *)(data + offset);
        if (request->nlmsg_len < sizeof(struct nlmsghdr) || request->nlmsg_len > length - offset) break;
        int result = 0;
        if ((request->nlmsg_flags & NLM_F_REQUEST) && request->nlmsg_type >= NLMSG_MIN_TYPE) {
            if (socket->common.protocol == NETLINK_ROUTE) result = route_request(&reply, request);
            else if (socket->common.protocol == NETLINK_GENERIC) result = generic_request(request);
            else result = -EOPNOTSUPP;
        }
        if (result < 0 || (result == 0 && (request->nlmsg_flags & NLM_F_ACK))) reply_error(&reply, request, result);
        offset += NLMSG_ALIGN(request->nlmsg_len);
    }
    reply_flush(&reply);
    kfree(datagram);
}

/* rtnetlink notifications for interface changes (Linux rtmsg_ifinfo and rtmsg_ifa). */
static void interface_changed(network_interface_t *interface, network_change_t change) {
    if (!listeners) return;
    struct nlmsghdr header = { 0, RTM_NEWLINK, 0, 0, 0 };
    netlink_origin_t origin = { 0, RTNLGRP_LINK };
    netlink_message_t message;
    if (change == NETWORK_CHANGE_LINK) {
        link_message(&message, interface, &header);
    } else {
        header.nlmsg_type = change == NETWORK_CHANGE_ADDRESS_ADDED ? RTM_NEWADDR : RTM_DELADDR;
        origin.group = RTNLGRP_IPV4_IFADDR;
        address_message(&message, interface, &header);
    }
    message_finish(&message);
    broadcast(NETLINK_ROUTE, message.bytes, message.length, &origin);
}

/* ── Socket family operations ────────────────────────────────────────── */

static int64_t netlink_bind(open_file_t *file, const socket_address_t *address) {
    netlink_socket_t *socket = file->private_data;
    struct sockaddr_nl requested;
    if (address->length < sizeof(requested)) return -EINVAL;
    memory_copy(&requested, address->bytes, sizeof(requested));
    if (requested.nl_family != AF_NETLINK) return -EINVAL;
    if (socket->port_id && requested.nl_pid != socket->port_id) return -EINVAL;
    int result = socket->port_id ? 0 : requested.nl_pid ? port_insert(socket, requested.nl_pid) : port_autobind(socket);
    if (result < 0) return result;
    uint32_t groups = requested.nl_groups;
    if (group_limit(socket->common.protocol) < 32) groups &= (1u << group_limit(socket->common.protocol)) - 1;
    groups_set(socket, (socket->groups & ~0xFFFFFFFFull) | groups);
    return 0;
}

static int64_t netlink_connect(open_file_t *file, const socket_address_t *address) {
    netlink_socket_t *socket = file->private_data;
    struct sockaddr_nl requested;
    if (address->length >= sizeof(uint16_t) && address->family == AF_UNSPEC) { socket->peer_port_id = 0; return 0; }
    if (address->length < sizeof(requested)) return -EINVAL;
    memory_copy(&requested, address->bytes, sizeof(requested));
    if (requested.nl_family != AF_NETLINK) return -EINVAL;
    if (requested.nl_groups && linux_current_process()->uid != 0) return -EPERM;
    socket->peer_port_id = requested.nl_pid;
    return port_autobind(socket);
}

static int64_t netlink_name(open_file_t *file, socket_address_t *address, int peer) {
    netlink_socket_t *socket = file->private_data;
    struct sockaddr_nl name = { AF_NETLINK, 0, peer ? socket->peer_port_id : socket->port_id, peer ? 0 : (uint32_t)socket->groups };
    memory_copy(address->bytes, &name, sizeof(name));
    address->length = sizeof(name);
    return 0;
}

/* A destination of port 0 is the kernel; other ports are user sockets of the same protocol. */
static int64_t netlink_send(open_file_t *file, socket_message_t *message, int flags) {
    (void)flags;
    netlink_socket_t *socket = file->private_data;
    struct sockaddr_nl destination = { AF_NETLINK, 0, socket->peer_port_id, 0 };
    if (message->address.length) {
        if (message->address.length < sizeof(destination) || message->address.family != AF_NETLINK) return -EINVAL;
        memory_copy(&destination, message->address.bytes, sizeof(destination));
        if (destination.nl_groups && linux_current_process()->uid != 0) return -EPERM;
    }
    uint64_t length = socket_message_length(message);
    if (length > socket->socket_options.send_buffer - 32) return -EMSGSIZE;
    int64_t result = port_autobind(socket);
    if (result < 0) return result;
    uint8_t *data = kmalloc(length ? length : 1);
    if (!data) return -ENOBUFS;
    if (socket_message_gather(message, 0, data, length) < length) { kfree(data); return -EFAULT; }
    netlink_origin_t origin = { socket->port_id, 0 };
    if (destination.nl_groups) {
        for (uint32_t group = 1; group <= 32; group++)
            if (destination.nl_groups & (1u << (group - 1))) { origin.group = group; broadcast(socket->common.protocol, data, (uint32_t)length, &origin); }
    }
    if (destination.nl_pid) {
        netlink_socket_t *receiver = port_find(socket->common.protocol, destination.nl_pid);
        if (receiver) deliver(receiver, data, (uint32_t)length, &origin);
        else if (!destination.nl_groups) result = -ECONNREFUSED;
    } else if (!destination.nl_groups) {
        kernel_receive(socket, data, (uint32_t)length);
    }
    kfree(data);
    return result < 0 ? result : (int64_t)length;
}

static int64_t netlink_receive(open_file_t *file, socket_message_t *message, int flags) {
    netlink_socket_t *socket = file->private_data;
    int64_t waited = socket_wait(file, readable, flags, 0);
    if (waited < 0) return waited;
    if (socket->overrun) { socket->overrun = 0; return -ENOBUFS; }   // Linux reports the drop before queued data
    network_packet_t *packet = socket->receive_queue.head;
    uint64_t capacity = socket_message_length(message);
    uint64_t wanted = packet->length < capacity ? packet->length : capacity;
    if (socket_message_scatter(message, 0, packet->data, wanted) < wanted) return -EFAULT;
    if (wanted < packet->length) message->flags |= MSG_TRUNC;
    struct sockaddr_nl source = { AF_NETLINK, 0, packet->source_address, packet->destination_address };
    memory_copy(message->address.bytes, &source, sizeof(source));
    message->address.length = sizeof(source);
    if (socket->options & (1u << NETLINK_PKTINFO)) {
        struct { struct cmsghdr header; uint32_t group; } control = {
            { sizeof(struct cmsghdr) + sizeof(uint32_t), SOL_NETLINK, NETLINK_PKTINFO }, packet->destination_address,
        };
        socket_message_put_control(message, &control.header);
    }
    int64_t result = (flags & MSG_TRUNC) ? (int64_t)packet->length : (int64_t)wanted;
    if (!(flags & MSG_PEEK)) network_packet_free(network_packet_queue_take(&socket->receive_queue));
    return result;
}

static int64_t membership_change(netlink_socket_t *socket, int group, int add) {
    if (group <= 0 || group > group_limit(socket->common.protocol)) return -EINVAL;
    int64_t result = port_autobind(socket);
    if (result < 0) return result;
    uint64_t bit = 1ull << (group - 1);
    groups_set(socket, add ? socket->groups | bit : socket->groups & ~bit);
    return 0;
}

static int64_t netlink_set_option(open_file_t *file, const socket_option_t *option) {
    netlink_socket_t *socket = file->private_data;
    if (option->level == SOL_SOCKET) return option->name == SO_PASSCRED ? 0 : inet_options_set(&socket->socket_options, option);
    if (option->level != SOL_NETLINK) return -ENOPROTOOPT;
    int value;
    if (option->length < sizeof(int32_t) || socket_option_integer(option, &value) < 0) return -EINVAL;
    switch (option->name) {
    case NETLINK_ADD_MEMBERSHIP:  return membership_change(socket, value, 1);
    case NETLINK_DROP_MEMBERSHIP: return membership_change(socket, value, 0);
    case NETLINK_PKTINFO: case NETLINK_BROADCAST_ERROR: case NETLINK_NO_ENOBUFS: case NETLINK_LISTEN_ALL_NSID:
    case NETLINK_CAP_ACK: case NETLINK_EXT_ACK: case NETLINK_GET_STRICT_CHK:
        if (value) socket->options |= 1u << option->name; else socket->options &= ~(1u << option->name);
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

static int64_t netlink_get_option(open_file_t *file, socket_option_t *option) {
    netlink_socket_t *socket = file->private_data;
    if (option->level == SOL_SOCKET) return inet_options_get(&socket->socket_options, option);
    if (option->level != SOL_NETLINK) return -ENOPROTOOPT;
    if (option->name == NETLINK_LIST_MEMBERSHIPS) {
        // Copies as much of the group bitmap as fits.
        uint32_t needed = sizeof(socket->groups), copied = option->length < needed ? option->length : needed;
        memory_copy(option->value, &socket->groups, copied);
        option->length = copied;
        return 0;
    }
    if (option->name < NETLINK_PKTINFO || option->name > NETLINK_GET_STRICT_CHK) return -ENOPROTOOPT;
    return socket_option_put_integer(option, (socket->options >> option->name) & 1);
}

static int netlink_poll(open_file_t *file, poll_table_t *table) {
    netlink_socket_t *socket = file->private_data;
    poll_wait(table, &socket->common.queue);
    return POLLOUT | POLLWRNORM | (readable(file) ? POLLIN | POLLRDNORM : 0) | (socket->overrun ? POLLERR : 0);
}

static int64_t netlink_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    (void)file;
    return network_interface_ioctl(request, argument);
}

static void netlink_release(open_file_t *file) {
    netlink_socket_t *socket = file->private_data;
    groups_set(socket, 0);
    if (socket->port_id) port_remove(socket);
    network_packet_queue_free_all(&socket->receive_queue);
    kfree(socket);
}

static const socket_family_operations_t netlink_family = {
    .bind = netlink_bind, .connect = netlink_connect, .send = netlink_send, .receive = netlink_receive, .name = netlink_name,
    .set_option = netlink_set_option, .get_option = netlink_get_option,
};

static const file_operations_t netlink_operations = {
    .read = socket_file_read, .write = socket_file_write, .poll = netlink_poll, .ioctl = netlink_ioctl, .release = netlink_release,
};

int netlink_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file) {
    if (type != SOCK_RAW && type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
    if (protocol != NETLINK_ROUTE && protocol != NETLINK_KOBJECT_UEVENT && protocol != NETLINK_GENERIC) return -EPROTONOSUPPORT;
    netlink_socket_t *socket = kmalloc(sizeof(netlink_socket_t));
    if (!socket) return -ENOMEM;
    memory_set(socket, 0, sizeof(netlink_socket_t));
    socket->common.family = &netlink_family;
    socket->common.domain = AF_NETLINK;
    socket->common.type = type;
    socket->common.protocol = protocol;
    inet_options_initialize(&socket->socket_options, NETLINK_BUFFER_DEFAULT, NETLINK_BUFFER_DEFAULT);
    network_interface_set_change_observer(interface_changed);
    *file = socket_file_create(&netlink_operations, &socket->common, status_flags);
    if (!*file) { kfree(socket); return -ENOMEM; }
    return 0;
}

