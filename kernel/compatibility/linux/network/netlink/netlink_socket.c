/* kernel/compatibility/linux/network/netlink/netlink_socket.c — AF_NETLINK sockets: NETLINK_ROUTE dumps and notifications, uevent and generic netlink sockets (see docs/kernel/linux-abi.md, "Netlink"). */
#include "compatibility/linux/network/inet/inet_socket.h"
#include "rtnetlink.h"
#include "generic_netlink.h"
#include "firewall_netlink.h"
#include "net/core/network_interface.h"
#include "net/ip/route.h"
#include "net/core/network_lock.h"
#include "sched/kernel_lock.h"
#include "mm/heap/heap.h"

/* Linux values (linux/netlink.h). */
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

#define NETLINK_MESSAGE_MAXIMUM 1024     /* longest message built here (a link with both statistics blocks) */
#define NETLINK_BUFFER_DEFAULT  212992   /* net.core.rmem_default and wmem_default */
#define NETLINK_GROUP_LIMIT     64
#define NETLINK_PORT_BUCKETS    64
#define NETLINK_FIRST_ROVER     (-4096)  /* Linux netlink_autobind: negative port ids for a process's later sockets */


typedef struct netlink_socket {
    socket_common_t        common;
    uint32_t               port_id;          /* 0 until bound */
    uint64_t               groups;           /* bit n-1 = multicast group n */
    uint32_t               peer_port_id;     /* connect(): default destination */
    uint32_t               options;          /* bit per NETLINK_* flag option */
    inet_options_t         socket_options;   /* SOL_SOCKET options, shared with AF_INET */
    int                    overrun;          /* a datagram was dropped: the next receive reports ENOBUFS */
    network_packet_queue_t receive_queue;    /* one datagram per packet; netlink_sender_port and netlink_group set */
    const netlink_dump_operations_t *dump;   /* a dump waiting for room in receive_queue */
    void                  *dump_context;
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
    uint32_t excluded_port;   /* broadcasts skip this socket (the sender), 0 = none */
} netlink_origin_t;

static int readable(open_file_t *file) {
    netlink_socket_t *socket = file->private_data;
    return socket->receive_queue.head != NULL || socket->overrun;
}

/* Queues a copy of the datagram; a full receive buffer drops it and reports ENOBUFS later, as Linux does. */
static int deliver(netlink_socket_t *socket, const uint8_t *data, uint32_t length, const netlink_origin_t *origin) {
    if (socket->receive_queue.bytes + length > socket->socket_options.receive_buffer) {
        if (!(socket->options & (1u << NETLINK_NO_ENOBUFS))) socket->overrun = 1;
        linux_wait_queue_wake(&socket->common.queue, LINUX_WAKE_ALL);
        return -EAGAIN;
    }
    network_packet_t *packet = network_packet_allocate(0, length);
    if (!packet) { socket->overrun = 1; return -EAGAIN; }
    memory_copy(packet->data, data, length);
    packet->netlink_sender_port = origin->sender_port;
    packet->netlink_group = origin->group;
    network_packet_queue_append(&socket->receive_queue, packet);
    linux_wait_queue_wake(&socket->common.queue, LINUX_WAKE_ALL);
    return 0;
}

/* Every group member but the sending port gets a copy (returns how many); netlink sockets still need the kernel lock. */
static int broadcast(int protocol, const uint8_t *data, uint32_t length, const netlink_origin_t *origin) {
    uint64_t bit = 1ull << (origin->group - 1);
    int delivered = 0;
    kernel_lock_acquire();
    for (netlink_socket_t *socket = listeners; socket; socket = socket->next_listener) {
        if (socket->common.protocol != protocol || !(socket->groups & bit)) continue;
        if (origin->excluded_port && socket->port_id == origin->excluded_port) continue;
        deliver(socket, data, length, origin);
        delivered++;
    }
    kernel_lock_release();
    return delivered;
}

int netlink_socket_unicast(int protocol, uint32_t port_id, const void *data, uint32_t length) {
    netlink_socket_t *socket = port_find(protocol, port_id);
    if (!socket) return -ECONNREFUSED;
    netlink_origin_t origin = { 0, 0, 0 };
    return deliver(socket, data, length, &origin);
}

int netlink_socket_broadcast(int protocol, const netlink_multicast_t *multicast, const void *data, uint32_t length) {
    if (!multicast->group || multicast->group > NETLINK_GROUP_LIMIT) return 0;
    netlink_origin_t origin = { 0, multicast->group, multicast->excluded_port };
    return broadcast(protocol, data, length, &origin);
}

/* ── Dumps that wait for room in the reader's queue ─────────────────── */

static void dump_end(netlink_socket_t *socket) {
    const netlink_dump_operations_t *operations = socket->dump;
    socket->dump = NULL;
    operations->finish(socket->dump_context);
}

/* Linux netlink_recvmsg: the next part is made once the queue holds at most half the receive buffer. */
static void dump_continue(netlink_socket_t *socket) {
    if (!socket->dump || socket->receive_queue.bytes > socket->socket_options.receive_buffer / 2) return;
    if (socket->dump->next(socket->dump_context) <= 0) dump_end(socket);
}

int netlink_socket_dump_start(int protocol, uint32_t port_id, const netlink_dump_operations_t *operations, void *context) {
    netlink_socket_t *socket = port_find(protocol, port_id);
    if (!socket) return -ECONNREFUSED;
    if (socket->dump) return -EBUSY;
    socket->dump = operations;
    socket->dump_context = context;
    dump_continue(socket);
    return 0;
}

void netlink_kobject_uevent_broadcast(const void *message, uint32_t length) {
    netlink_origin_t origin = { 0, NETLINK_KOBJECT_UEVENT_GROUP, 0 };
    broadcast(NETLINK_KOBJECT_UEVENT, message, length, &origin);
}

/* ── Message building ────────────────────────────────────────────────── */

void *netlink_message_start(netlink_message_t *message, const struct nlmsghdr *header, uint32_t family_length) {
    uint32_t length = sizeof(struct nlmsghdr) + NLMSG_ALIGN(family_length);
    message->overflow = length > message->capacity;
    message->length = message->overflow ? 0 : length;
    if (message->overflow) return NULL;
    memory_set(message->bytes, 0, length);
    memory_copy(message->bytes, header, sizeof(*header));
    return message->bytes + sizeof(struct nlmsghdr);
}

void netlink_attribute_put(netlink_message_t *message, uint16_t type, const void *data, uint32_t length) {
    struct nlattr attribute = { (uint16_t)(sizeof(struct nlattr) + length), type };
    uint32_t total = NLMSG_ALIGN(sizeof(attribute) + length);
    if (message->overflow || message->length + total > message->capacity) { message->overflow = 1; return; }
    memory_set(message->bytes + message->length, 0, total);
    memory_copy(message->bytes + message->length, &attribute, sizeof(attribute));
    if (length) memory_copy(message->bytes + message->length + sizeof(attribute), data, length);
    message->length += total;
}

void netlink_attribute_put_u32(netlink_message_t *message, uint16_t type, uint32_t value) {
    netlink_attribute_put(message, type, &value, sizeof(value));
}

static void attribute_put_u8(netlink_message_t *message, uint16_t type, uint8_t value) { netlink_attribute_put(message, type, &value, 1); }

uint32_t netlink_nest_start(netlink_message_t *message, uint16_t type) {
    uint32_t start = message->length;
    netlink_attribute_put(message, type, NULL, 0);
    return start;
}

void netlink_nest_end(netlink_message_t *message, uint32_t start) {
    if (message->overflow) return;
    uint16_t length = (uint16_t)(message->length - start);
    memory_copy(message->bytes + start, &length, sizeof(length));
}

void netlink_message_finish(netlink_message_t *message) {
    uint32_t length = message->length;
    memory_copy(message->bytes, &length, sizeof(length));
}

const struct nlattr *netlink_attribute_find(const struct nlmsghdr *request, uint32_t family_length, uint16_t type) {
    uint32_t offset = sizeof(struct nlmsghdr) + NLMSG_ALIGN(family_length);
    while (offset + sizeof(struct nlattr) <= request->nlmsg_len) {
        const struct nlattr *attribute = (const struct nlattr *)((const uint8_t *)request + offset);
        if (attribute->nla_len < sizeof(struct nlattr) || offset + attribute->nla_len > request->nlmsg_len) return NULL;
        if ((attribute->nla_type & NLA_TYPE_MASK) == type) return attribute;
        offset += NLMSG_ALIGN(attribute->nla_len);
    }
    return NULL;
}

/* A message buffer on the stack, large enough for everything NETLINK_ROUTE builds. */
typedef struct {
    uint8_t           bytes[NETLINK_MESSAGE_MAXIMUM];
    netlink_message_t message;
} message_storage_t;

static netlink_message_t *message_begin(message_storage_t *storage) {
    storage->message = (netlink_message_t){ storage->bytes, 0, sizeof(storage->bytes), 0 };
    return &storage->message;
}

/* Collects reply messages into datagrams of at most NETLINK_GOOD_SIZE bytes for one socket. */
typedef struct {
    netlink_socket_t *socket;
    uint8_t          *datagram;
    uint32_t          length;
} netlink_reply_t;

static void reply_flush(netlink_reply_t *reply) {
    if (!reply->length) return;
    netlink_origin_t origin = { 0, 0, 0 };
    deliver(reply->socket, reply->datagram, reply->length, &origin);
    reply->length = 0;
}

static void reply_append(netlink_reply_t *reply, netlink_message_t *message) {
    netlink_message_finish(message);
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
    message_storage_t storage;
    netlink_message_t *message = message_begin(&storage);
    uint8_t *body = netlink_message_start(message, &header, sizeof(int32_t) + echoed);
    memory_copy(body, &error, sizeof(int32_t));
    memory_copy(body + sizeof(int32_t), request, echoed);
    reply_append(reply, message);
}

static void reply_done(netlink_reply_t *reply, const struct nlmsghdr *request) {
    struct nlmsghdr header = { 0, NLMSG_DONE, NLM_F_MULTI, request->nlmsg_seq, reply->socket->port_id };
    message_storage_t storage;
    netlink_message_t *message = message_begin(&storage);
    netlink_message_start(message, &header, sizeof(int32_t));
    reply_append(reply, message);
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
    netlink_attribute_put(message, IFLA_STATS64, values, sizeof(values));
    netlink_attribute_put(message, IFLA_STATS, narrow, sizeof(narrow));
}

static void link_message(netlink_message_t *message, const network_interface_t *interface, const struct nlmsghdr *header) {
    struct ifinfomsg *information = netlink_message_start(message, header, sizeof(struct ifinfomsg));
    if (!information) return;
    int loopback = interface->hardware_type == ARPHRD_LOOPBACK;
    information->ifi_type = interface->hardware_type;
    information->ifi_index = interface->index;
    information->ifi_flags = network_interface_flags(interface);
    netlink_attribute_put(message, IFLA_IFNAME, interface->name, (uint32_t)string_length(interface->name) + 1);
    netlink_attribute_put_u32(message, IFLA_TXQLEN, TRANSMIT_QUEUE_LENGTH);
    attribute_put_u8(message, IFLA_OPERSTATE, loopback ? IF_OPER_UNKNOWN : network_interface_is_running(interface) ? IF_OPER_UP : IF_OPER_DOWN);
    attribute_put_u8(message, IFLA_LINKMODE, 0);
    netlink_attribute_put_u32(message, IFLA_MTU, interface->mtu);
    attribute_put_u8(message, IFLA_CARRIER, (uint8_t)(interface->link.up != 0));
    static const uint8_t ethernet_broadcast[MAC_ADDRESS_LENGTH] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    static const uint8_t zero[MAC_ADDRESS_LENGTH];
    netlink_attribute_put(message, IFLA_ADDRESS, interface->mac_address, MAC_ADDRESS_LENGTH);
    if (!loopback) netlink_attribute_put(message, IFLA_PERM_ADDRESS, interface->permanent_mac_address, MAC_ADDRESS_LENGTH);
    netlink_attribute_put(message, IFLA_BROADCAST, loopback ? zero : ethernet_broadcast, MAC_ADDRESS_LENGTH);
    link_statistics_put(message, interface);
}

static uint32_t lifetime_left(uint64_t deadline, uint64_t now) {
    if (!deadline) return INFINITY_LIFE_TIME;
    return deadline > now ? (uint32_t)((deadline - now) / 1000) : 0;
}

static void address_message(netlink_message_t *message, const network_interface_t *interface, const struct nlmsghdr *header) {
    const network_address_t *ipv4 = &interface->ipv4;
    struct ifaddrmsg *information = netlink_message_start(message, header, sizeof(struct ifaddrmsg));
    if (!information) return;
    information->ifa_family = AF_INET;
    information->ifa_prefixlen = ipv4->prefix_length;
    information->ifa_flags = (uint8_t)ipv4->flags;
    information->ifa_scope = ipv4->scope;
    information->ifa_index = (uint32_t)interface->index;
    netlink_attribute_put(message, IFA_ADDRESS, &ipv4->address, sizeof(ip4_t));
    netlink_attribute_put(message, IFA_LOCAL, &ipv4->address, sizeof(ip4_t));
    if (ipv4->broadcast) netlink_attribute_put(message, IFA_BROADCAST, &ipv4->broadcast, sizeof(ip4_t));
    netlink_attribute_put(message, IFA_LABEL, interface->name, (uint32_t)string_length(interface->name) + 1);
    netlink_attribute_put_u32(message, IFA_FLAGS, ipv4->flags);
    uint64_t now = network_milliseconds();
    struct ifa_cacheinfo cache = {
        lifetime_left(ipv4->preferred_until, now), lifetime_left(ipv4->valid_until, now),
        (uint32_t)(ipv4->created / 10), (uint32_t)(ipv4->updated / 10),   // hundredths of a second since boot
    };
    netlink_attribute_put(message, IFA_CACHEINFO, &cache, sizeof(cache));
}

static void route_message(netlink_message_t *message, const route_t *route, const struct nlmsghdr *header) {
    struct rtmsg *information = netlink_message_start(message, header, sizeof(struct rtmsg));
    if (!information) return;
    int local = route->scope == RT_SCOPE_HOST;
    information->rtm_family = AF_INET;
    information->rtm_dst_len = route->prefix_length;
    information->rtm_table = local ? RT_TABLE_LOCAL : RT_TABLE_MAIN;
    information->rtm_protocol = route->protocol;
    information->rtm_scope = route->scope;
    information->rtm_type = local ? RTN_LOCAL : RTN_UNICAST;
    netlink_attribute_put_u32(message, RTA_TABLE, information->rtm_table);
    if (route->prefix_length) netlink_attribute_put(message, RTA_DST, &route->destination, sizeof(ip4_t));
    if (route->metric) netlink_attribute_put_u32(message, RTA_PRIORITY, route->metric);
    if (route->preferred_source) netlink_attribute_put(message, RTA_PREFSRC, &route->preferred_source, sizeof(ip4_t));
    if (route->gateway) netlink_attribute_put(message, RTA_GATEWAY, &route->gateway, sizeof(ip4_t));
    netlink_attribute_put_u32(message, RTA_OIF, (uint32_t)route->interface_index);
}

/* ── NETLINK_ROUTE requests ──────────────────────────────────────────── */

int netlink_attribute_copy(const netlink_request_view_t *view, uint16_t type, void *value, uint32_t length) {
    const struct nlattr *attribute = netlink_attribute_find(view->header, view->family_length, type);
    if (!attribute) return 0;
    if (attribute->nla_len < sizeof(struct nlattr) + length) return -EINVAL;
    memory_copy(value, attribute + 1, length);
    return 1;
}

static int may_administer(void) { return capable(CAP_NET_ADMIN); }

/* The interface a link request names: ifi_index, else IFLA_IFNAME. */
static network_interface_t *link_target(const struct nlmsghdr *request) {
    const struct ifinfomsg *query = (const struct ifinfomsg *)(request + 1);
    if (query->ifi_index > 0) return network_interface_find(query->ifi_index);
    const struct nlattr *name = netlink_attribute_find(request, sizeof(struct ifinfomsg), IFLA_IFNAME);
    if (!name) return NULL;
    char text[NETWORK_INTERFACE_NAME_LENGTH] = { 0 };
    uint32_t length = name->nla_len - sizeof(struct nlattr);
    memory_copy(text, name + 1, length < sizeof(text) - 1 ? length : sizeof(text) - 1);
    return network_interface_find_by_name(text);
}

/* RTM_GETLINK without NLM_F_DUMP: one interface by index or IFLA_IFNAME. */
static int link_get(netlink_reply_t *reply, const struct nlmsghdr *request) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct ifinfomsg)) return -EINVAL;
    network_interface_t *interface = link_target(request);
    if (!interface) return -ENODEV;
    struct nlmsghdr header = { 0, RTM_NEWLINK, 0, request->nlmsg_seq, reply->socket->port_id };
    message_storage_t storage;
    netlink_message_t *message = message_begin(&storage);
    link_message(message, interface, &header);
    reply_append(reply, message);
    return 0;
}

/* RTM_NEWLINK on an existing interface (Linux do_setlink): the MAC address, the MTU and the IFF_UP flag; creating links is not supported. */
static int link_change(const struct nlmsghdr *request) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct ifinfomsg)) return -EINVAL;
    const struct ifinfomsg *change = (const struct ifinfomsg *)(request + 1);
    network_interface_t *interface = link_target(request);
    if (!interface) return (request->nlmsg_flags & NLM_F_CREATE) ? -EOPNOTSUPP : -ENODEV;
    if (request->nlmsg_flags & NLM_F_EXCL) return -EEXIST;
    netlink_request_view_t view = { request, sizeof(struct ifinfomsg) };
    uint8_t mac_address[MAC_ADDRESS_LENGTH];
    int has_address = netlink_attribute_copy(&view, IFLA_ADDRESS, mac_address, sizeof(mac_address));
    if (has_address < 0) return -EINVAL;
    if (has_address) {
        int result = network_interface_set_mac_address(interface, mac_address);
        if (result < 0) return result;
    }
    uint32_t mtu;
    int has_mtu = netlink_attribute_copy(&view, IFLA_MTU, &mtu, sizeof(mtu));
    if (has_mtu < 0 || (has_mtu && network_interface_set_mtu(interface, mtu) < 0)) return -EINVAL;
    if (!change->ifi_flags && !change->ifi_change) return 0;
    // Linux rtnl_dev_combine_flags: ifi_change selects the flags to change, 0 means all of them.
    uint32_t selected = change->ifi_change ? change->ifi_change : 0xFFFFFFFFu;
    if (!(selected & IFF_UP)) return 0;
    return network_interface_set_up(interface, (change->ifi_flags & IFF_UP) != 0);   // may sleep: interface is not used afterwards
}

/* The family byte of a request (AF_UNSPEC when absent): Linux rtnetlink dispatches by it, AF_UNSPEC dumps every family. */
static uint8_t request_family(const struct nlmsghdr *request) {
    return request->nlmsg_len > sizeof(*request) ? *(const uint8_t *)(request + 1) : AF_UNSPEC;
}

static void address_dump(netlink_reply_t *reply, netlink_message_t *message, struct nlmsghdr *header, uint8_t family) {
    header->nlmsg_type = RTM_NEWADDR;
    for (int position = 0; position < network_interface_count(); position++) {
        network_interface_t *interface = network_interface_at(position);
        if (family != AF_INET6 && interface->has_address) {
            address_message(message, interface, header);
            reply_append(reply, message);
        }
        for (int index = 0; family != AF_INET && interface->ipv6 && index < interface->ipv6->address_count; index++) {
            rtnetlink_ipv6_address_message(message, interface, &interface->ipv6->addresses[index], header);
            reply_append(reply, message);
        }
    }
}

static void routes_dump(netlink_reply_t *reply, netlink_message_t *message, struct nlmsghdr *header, uint8_t family) {
    header->nlmsg_type = RTM_NEWROUTE;
    for (int position = 0; family != AF_INET6 && position < route_count(); position++) {
        route_message(message, route_at(position), header);
        reply_append(reply, message);
    }
    for (int position = 0; family != AF_INET && position < ipv6_route_count(); position++) {
        rtnetlink_ipv6_route_message(message, ipv6_route_at(position), header);
        reply_append(reply, message);
    }
}

static void route_dump(netlink_reply_t *reply, const struct nlmsghdr *request) {
    struct nlmsghdr header = { 0, RTM_NEWLINK, NLM_F_MULTI, request->nlmsg_seq, reply->socket->port_id };
    message_storage_t storage;
    netlink_message_t *message = message_begin(&storage);
    uint8_t family = request_family(request);
    if (request->nlmsg_type == RTM_GETADDR) address_dump(reply, message, &header, family);
    else if (request->nlmsg_type == RTM_GETROUTE) routes_dump(reply, message, &header, family);
    else for (int position = 0; position < network_interface_count(); position++) {
        link_message(message, network_interface_at(position), &header);
        reply_append(reply, message);
    }
    reply_done(reply, request);
}

/* The parsed body of an RTM_NEWADDR or RTM_DELADDR request. */
typedef struct {
    const struct ifaddrmsg *message;
    ip4_t                   local;
    int                     has_local;
    ip4_t                   peer;
    int                     has_peer;
} address_request_t;

static int address_request_parse(const struct nlmsghdr *request, address_request_t *parsed) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct ifaddrmsg)) return -EINVAL;
    parsed->message = (const struct ifaddrmsg *)(request + 1);
    if (parsed->message->ifa_family != AF_INET) return -EAFNOSUPPORT;
    if (parsed->message->ifa_prefixlen > 32) return -EINVAL;
    netlink_request_view_t view = { request, sizeof(struct ifaddrmsg) };
    parsed->has_local = netlink_attribute_copy(&view, IFA_LOCAL, &parsed->local, sizeof(ip4_t));
    parsed->has_peer = netlink_attribute_copy(&view, IFA_ADDRESS, &parsed->peer, sizeof(ip4_t));
    return parsed->has_local < 0 || parsed->has_peer < 0 ? -EINVAL : 0;
}

/* Lifetimes and flags of a new address (Linux rtm_to_ifaddr); an infinite valid lifetime makes it permanent. */
static int address_lifetimes(const struct nlmsghdr *request, const address_request_t *parsed, network_address_request_t *address) {
    netlink_request_view_t view = { request, sizeof(struct ifaddrmsg) };
    struct ifa_cacheinfo cache = { INFINITY_LIFE_TIME, INFINITY_LIFE_TIME, 0, 0 };
    uint32_t flags = parsed->message->ifa_flags;
    if (netlink_attribute_copy(&view, IFA_CACHEINFO, &cache, sizeof(cache)) < 0 || netlink_attribute_copy(&view, IFA_FLAGS, &flags, sizeof(flags)) < 0)
        return -EINVAL;
    if (!cache.ifa_valid || cache.ifa_prefered > cache.ifa_valid) return -EINVAL;
    address->address = parsed->local;
    address->prefix_length = parsed->message->ifa_prefixlen;
    address->flags = cache.ifa_valid == INFINITY_LIFE_TIME ? flags | IFA_F_PERMANENT : flags & ~IFA_F_PERMANENT;
    address->valid_lifetime = cache.ifa_valid == INFINITY_LIFE_TIME ? 0 : cache.ifa_valid;
    address->preferred_lifetime = cache.ifa_prefered == INFINITY_LIFE_TIME ? 0 : cache.ifa_prefered;
    return 0;
}

/* Linux inet_rtm_newaddr, with one IPv4 address per interface: a different address replaces the old one only with NLM_F_REPLACE. */
static int address_add(const struct nlmsghdr *request) {
    address_request_t parsed;
    int result = address_request_parse(request, &parsed);
    if (result < 0) return result;
    if (!parsed.has_local) return -EINVAL;
    network_interface_t *interface = network_interface_find((int)parsed.message->ifa_index);
    if (!interface) return -ENODEV;
    if (parsed.has_peer && parsed.peer != parsed.local) return -EOPNOTSUPP;   // point-to-point peers
    network_address_request_t address;
    result = address_lifetimes(request, &parsed, &address);
    if (result < 0) return result;
    int same = interface->has_address && interface->ipv4.address == address.address &&
               interface->ipv4.prefix_length == address.prefix_length;
    int replace = (request->nlmsg_flags & NLM_F_REPLACE) && !(request->nlmsg_flags & NLM_F_EXCL);
    if (same && !replace) return -EEXIST;
    if (!same && interface->has_address && !replace) return -EBUSY;
    network_interface_set_address(interface, &address);
    return 0;
}

/* Linux inet_rtm_deladdr: IFA_LOCAL and IFA_ADDRESS/prefix narrow the match; without them the address goes. */
static int address_delete(const struct nlmsghdr *request) {
    address_request_t parsed;
    int result = address_request_parse(request, &parsed);
    if (result < 0) return result;
    network_interface_t *interface = network_interface_find((int)parsed.message->ifa_index);
    if (!interface) return -ENODEV;
    const network_address_t *ipv4 = &interface->ipv4;
    uint32_t mask = ip4_prefix_mask(ipv4->prefix_length);
    if (!interface->has_address || (parsed.has_local && parsed.local != ipv4->address)) return -EADDRNOTAVAIL;
    if (parsed.has_peer && (parsed.message->ifa_prefixlen != ipv4->prefix_length || ((parsed.peer ^ ipv4->address) & mask)))
        return -EADDRNOTAVAIL;
    network_interface_clear_address(interface);
    return 0;
}

/* The interface on whose subnet gateway lies; only `required` is tried when it is given. */
static network_interface_t *gateway_interface(ip4_t gateway, network_interface_t *required) {
    for (int position = 0; position < network_interface_count(); position++) {
        network_interface_t *interface = network_interface_at(position);
        if (required && interface != required) continue;
        uint32_t mask = ip4_prefix_mask(interface->ipv4.prefix_length);
        if (interface->has_address && interface->hardware_type != ARPHRD_LOOPBACK && !((gateway ^ interface->ipv4.address) & mask))
            return interface;
    }
    return NULL;
}

/* Reads an IPv4 RTM_NEWROUTE/RTM_DELROUTE (Linux rtm_to_fib_config); only the main table and unicast routes exist here. */
static int route_request_parse(const struct nlmsghdr *request, route_t *pattern) {
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + sizeof(struct rtmsg)) return -EINVAL;
    const struct rtmsg *message = (const struct rtmsg *)(request + 1);
    if (message->rtm_family != AF_INET) return -EAFNOSUPPORT;
    if (message->rtm_dst_len > 32 || message->rtm_src_len) return -EINVAL;
    netlink_request_view_t view = { request, sizeof(struct rtmsg) };
    uint32_t table = message->rtm_table, interface_index = 0;
    *pattern = (route_t){ .prefix_length = message->rtm_dst_len, .protocol = message->rtm_protocol, .scope = message->rtm_scope,
                          .metric = UINT32_MAX };
    int results[] = {
        netlink_attribute_copy(&view, RTA_TABLE, &table, sizeof(table)),
        netlink_attribute_copy(&view, RTA_DST, &pattern->destination, sizeof(ip4_t)),
        netlink_attribute_copy(&view, RTA_GATEWAY, &pattern->gateway, sizeof(ip4_t)),
        netlink_attribute_copy(&view, RTA_OIF, &interface_index, sizeof(interface_index)),
        netlink_attribute_copy(&view, RTA_PREFSRC, &pattern->preferred_source, sizeof(ip4_t)),
        netlink_attribute_copy(&view, RTA_PRIORITY, &pattern->metric, sizeof(pattern->metric)),
    };
    for (uint32_t index = 0; index < sizeof(results) / sizeof(results[0]); index++)
        if (results[index] < 0) return -EINVAL;
    pattern->interface_index = (int)interface_index;
    if (pattern->destination & ~ip4_prefix_mask(pattern->prefix_length)) return -EINVAL;
    if (table != RT_TABLE_UNSPEC && table != RT_TABLE_MAIN) return -EOPNOTSUPP;
    int unicast = message->rtm_type == RTN_UNICAST || (request->nlmsg_type == RTM_DELROUTE && message->rtm_type == RTN_UNSPEC);
    return unicast ? 0 : -EOPNOTSUPP;
}

/* Linux fib_table_insert: NLM_F_EXCL refuses an existing route, NLM_F_REPLACE replaces it, a new one needs NLM_F_CREATE. */
static int route_add_request(const struct nlmsghdr *request) {
    route_t route;
    int result = route_request_parse(request, &route);
    if (result < 0) return result;
    if (route.metric == UINT32_MAX) route.metric = 0;
    network_interface_t *interface = route.interface_index ? network_interface_find(route.interface_index) : NULL;
    if (route.interface_index && !interface) return -ENODEV;
    if (route.gateway && !(interface = gateway_interface(route.gateway, interface))) return -ENETUNREACH;
    if (!interface) return -ENODEV;
    route.interface_index = interface->index;
    if (!route.preferred_source && interface->has_address) route.preferred_source = interface->ipv4.address;
    int exists = route_find(route.destination, route.prefix_length, route.metric) != NULL;
    if (exists && (request->nlmsg_flags & NLM_F_EXCL)) return -EEXIST;
    if (exists && !(request->nlmsg_flags & NLM_F_REPLACE)) return -EEXIST;
    if (!exists && !(request->nlmsg_flags & NLM_F_CREATE)) return -ENOENT;
    return route_add(&route);
}

static int route_delete_request(const struct nlmsghdr *request) {
    route_t pattern;
    int result = route_request_parse(request, &pattern);
    return result < 0 ? result : route_remove(&pattern);
}

static int route_request_changes(uint16_t type) {
    return type == RTM_NEWLINK || type == RTM_DELLINK || type == RTM_NEWADDR || type == RTM_DELADDR ||
           type == RTM_NEWROUTE || type == RTM_DELROUTE;
}

/* Returns 0 (an ACK follows when asked for), 1 when the dump already answered, or a negative errno. */
static int route_request(netlink_reply_t *reply, const struct nlmsghdr *request) {
    int dump = (request->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    if (route_request_changes(request->nlmsg_type) && !may_administer()) return -EPERM;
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
    case RTM_NEWLINK:   return link_change(request);
    case RTM_NEWADDR:
    case RTM_DELADDR:
        if (request_family(request) == AF_INET6) return rtnetlink_ipv6_address_request(request);
        return request->nlmsg_type == RTM_NEWADDR ? address_add(request) : address_delete(request);
    case RTM_NEWROUTE:
    case RTM_DELROUTE:
        if (request_family(request) == AF_INET6) return rtnetlink_ipv6_route_request(request);
        return request->nlmsg_type == RTM_NEWROUTE ? route_add_request(request) : route_delete_request(request);
    default:            return -EOPNOTSUPP;   // RTM_DELLINK too: no interface here can be deleted from userspace
    }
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
            if (socket->common.protocol == NETLINK_ROUTE) {
                network_lock_acquire();
                result = route_request(&reply, request);
                network_lock_release();
            } else if (socket->common.protocol == NETLINK_GENERIC) {
                reply_flush(&reply);   // generic families answer straight into the queue: keep the order
                netlink_sender_t sender = { socket->port_id, may_administer() };
                result = generic_netlink_receive(request, &sender);
            } else {
                result = -EOPNOTSUPP;
            }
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
    netlink_origin_t origin = { 0, RTNLGRP_LINK, 0 };
    message_storage_t storage;
    netlink_message_t *message = message_begin(&storage);
    if (change == NETWORK_CHANGE_LINK || change == NETWORK_CHANGE_REMOVED) {
        if (change == NETWORK_CHANGE_REMOVED) header.nlmsg_type = RTM_DELLINK;
        link_message(message, interface, &header);
    } else {
        header.nlmsg_type = change == NETWORK_CHANGE_ADDRESS_ADDED ? RTM_NEWADDR : RTM_DELADDR;
        origin.group = RTNLGRP_IPV4_IFADDR;
        address_message(message, interface, &header);
    }
    netlink_message_finish(message);
    broadcast(NETLINK_ROUTE, message->bytes, message->length, &origin);
}

/* RTM_NEWADDR and RTM_DELADDR for IPv6 address changes (Linux inet6_ifa_notify). */
static void ipv6_address_changed(network_interface_t *interface, const ipv6_address_t *address, int added) {
    if (!listeners) return;
    struct nlmsghdr header = { 0, added ? RTM_NEWADDR : RTM_DELADDR, 0, 0, 0 };
    netlink_origin_t origin = { 0, RTNLGRP_IPV6_IFADDR, 0 };
    message_storage_t storage;
    netlink_message_t *message = message_begin(&storage);
    rtnetlink_ipv6_address_message(message, interface, address, &header);
    netlink_message_finish(message);
    broadcast(NETLINK_ROUTE, message->bytes, message->length, &origin);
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
    if (requested.nl_groups && !capable(CAP_NET_ADMIN)) return -EPERM;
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
        if (destination.nl_groups && !capable(CAP_NET_ADMIN)) return -EPERM;
    }
    uint64_t length = socket_message_length(message);
    if (length > socket->socket_options.send_buffer - 32) return -EMSGSIZE;
    int64_t result = port_autobind(socket);
    if (result < 0) return result;
    uint8_t *data = kmalloc(length ? length : 1);
    if (!data) return -ENOBUFS;
    if (socket_message_gather(message, 0, data, length) < length) { kfree(data); return -EFAULT; }
    netlink_origin_t origin = { socket->port_id, 0, socket->port_id };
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
    struct sockaddr_nl source = { AF_NETLINK, 0, packet->netlink_sender_port, packet->netlink_group };
    memory_copy(message->address.bytes, &source, sizeof(source));
    message->address.length = sizeof(source);
    if (socket->options & (1u << NETLINK_PKTINFO)) {
        struct { struct cmsghdr header; uint32_t group; } control = {
            { sizeof(struct cmsghdr) + sizeof(uint32_t), SOL_NETLINK, NETLINK_PKTINFO }, packet->netlink_group,
        };
        socket_message_put_control(message, &control.header);
    }
    int64_t result = (flags & MSG_TRUNC) ? (int64_t)packet->length : (int64_t)wanted;
    if (!(flags & MSG_PEEK)) {
        network_packet_free(network_packet_queue_take(&socket->receive_queue));
        dump_continue(socket);
    }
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
    if (socket->dump) dump_end(socket);
    groups_set(socket, 0);
    if (socket->port_id) port_remove(socket);
    if (socket->port_id && socket->common.protocol == NETLINK_GENERIC) generic_netlink_socket_released(socket->port_id);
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

/* The observers and the generic family are global state that netlink keeps under the kernel lock. */
static void observers_register(int protocol) {
    kernel_lock_acquire();
    network_interface_set_change_observer(interface_changed);
    ipv6_set_address_observer(ipv6_address_changed);
    if (protocol == NETLINK_GENERIC) firewall_netlink_register();
    kernel_lock_release();
}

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
    inet_options_initialize(&socket->socket_options, 0, NETLINK_BUFFER_DEFAULT, NETLINK_BUFFER_DEFAULT);
    observers_register(protocol);
    *file = socket_file_create(&netlink_operations, &socket->common, status_flags);
    if (!*file) { kfree(socket); return -ENOMEM; }
    return 0;
}
