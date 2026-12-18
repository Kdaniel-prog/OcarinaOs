/* kernel/compatibility/linux/network/netlink/netlink.h — netlink wire format, message building and delivery shared by the AF_NETLINK sockets and generic netlink (see docs/kernel/linux-abi.md, "Netlink"). */
#pragma once
#include <stdint.h>

/* Linux values (linux/netlink.h). */
#define NETLINK_ROUTE           0
#define NETLINK_KOBJECT_UEVENT  15
#define NETLINK_KOBJECT_UEVENT_GROUP 1   /* Linux sends kernel uevents to group 1 only */
#define NETLINK_GENERIC         16
#define NLMSG_ERROR             2
#define NLMSG_DONE              3
#define NLMSG_MIN_TYPE          0x10
#define NLM_F_REQUEST           0x01
#define NLM_F_MULTI             0x02
#define NLM_F_ACK               0x04
#define NLM_F_ECHO              0x08
#define NLM_F_ROOT              0x100
#define NLM_F_MATCH             0x200
#define NLM_F_DUMP              (NLM_F_ROOT | NLM_F_MATCH)
#define NLM_F_REPLACE           0x100
#define NLM_F_EXCL              0x200
#define NLM_F_CREATE            0x400
#define NLM_F_CAPPED            0x100
#define NLA_F_NESTED            0x8000
#define NLA_TYPE_MASK           0x3FFF
#define NETLINK_GOOD_SIZE       3776     /* Linux NLMSG_GOODSIZE with 4 KiB pages: one reply datagram */

struct sockaddr_nl { uint16_t nl_family; uint16_t nl_pad; uint32_t nl_pid; uint32_t nl_groups; };
struct nlmsghdr { uint32_t nlmsg_len; uint16_t nlmsg_type; uint16_t nlmsg_flags; uint32_t nlmsg_seq; uint32_t nlmsg_pid; };
struct nlattr { uint16_t nla_len; uint16_t nla_type; };

#define NLMSG_ALIGN(length) (((length) + 3u) & ~3u)

/* A message under construction in a caller-supplied buffer; an attribute that does not fit sets overflow. */
typedef struct {
    uint8_t *bytes;
    uint32_t length;
    uint32_t capacity;
    int      overflow;
} netlink_message_t;

/* Writes the header and a zeroed family header of family_length bytes; returns the family header. */
void    *netlink_message_start(netlink_message_t *message, const struct nlmsghdr *header, uint32_t family_length);
void     netlink_attribute_put(netlink_message_t *message, uint16_t type, const void *data, uint32_t length);
void     netlink_attribute_put_u32(netlink_message_t *message, uint16_t type, uint32_t value);
/* A nested attribute: start returns its offset, end fixes its length. */
uint32_t netlink_nest_start(netlink_message_t *message, uint16_t type);
void     netlink_nest_end(netlink_message_t *message, uint32_t start);
/* Stores the final length in the header. */
void     netlink_message_finish(netlink_message_t *message);
/* The first attribute of the given type after a family header of family_length bytes, NULL if absent or malformed. */
const struct nlattr *netlink_attribute_find(const struct nlmsghdr *request, uint32_t family_length, uint16_t type);
/* A request and the size of its family header, for reading attributes. */
typedef struct {
    const struct nlmsghdr *header;
    uint32_t               family_length;
} netlink_request_view_t;
/* 1 and the value copied, 0 when the attribute is absent, -EINVAL when it is shorter than length. */
int netlink_attribute_copy(const netlink_request_view_t *view, uint16_t type, void *value, uint32_t length);

/* Queues one datagram for the socket bound to port_id: 0, -ECONNREFUSED (no such socket) or -EAGAIN (its buffer is full). */
int netlink_socket_unicast(int protocol, uint32_t port_id, const void *data, uint32_t length);
typedef struct {
    uint32_t group;
    uint32_t excluded_port;   /* 0 = none */
} netlink_multicast_t;

/* Queues one datagram for every member of the group except excluded_port; returns how many sockets got it. */
int netlink_socket_broadcast(int protocol, const netlink_multicast_t *multicast, const void *data, uint32_t length);

/* A dump that continues whenever its reader has drained the socket to half its receive buffer (Linux netlink_dump). */
typedef struct {
    int  (*next)(void *context);     /* queues the next part with netlink_socket_unicast; > 0 while more follows */
    void (*finish)(void *context);   /* the dump ended or its socket closed */
} netlink_dump_operations_t;

/* Runs the first part at once; -EBUSY while the socket has another dump, -ECONNREFUSED without the socket. */
int netlink_socket_dump_start(int protocol, uint32_t port_id, const netlink_dump_operations_t *operations, void *context);
