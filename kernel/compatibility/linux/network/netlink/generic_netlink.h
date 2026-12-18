/* kernel/compatibility/linux/network/netlink/generic_netlink.h — NETLINK_GENERIC family registry and the nlctrl controller (see docs/kernel/linux-abi.md, "Netlink"). */
#pragma once
#include "netlink.h"

#define GENL_HEADER_LENGTH 4
struct genlmsghdr { uint8_t command; uint8_t version; uint16_t reserved; };

/* One command as nlctrl lists it: Linux GENL_* operation flags plus GENL_CMD_CAP_DO, _DUMP and _HASPOL. */
typedef struct {
    uint32_t command;
    uint32_t flags;
} generic_netlink_operation_t;

/* The socket a request came from. */
typedef struct {
    uint32_t port_id;
    int      privileged;   /* CAP_NET_ADMIN */
} netlink_sender_t;

typedef struct generic_netlink_family generic_netlink_family_t;
struct generic_netlink_family {
    const char                        *name;
    uint32_t                           version;
    uint32_t                           header_size;
    uint32_t                           maximum_attribute;
    const generic_netlink_operation_t *operations;
    uint32_t                           operation_count;
    const char *const                 *group_names;
    uint32_t                           group_count;
    /* 0 (an ACK follows when asked for), 1 (a dump answers instead), or a negative errno. */
    int  (*receive)(generic_netlink_family_t *family, const struct nlmsghdr *request, const netlink_sender_t *sender);
    void                              *context;
    uint16_t                           id;            /* set by generic_netlink_register */
    uint32_t                           first_group;   /* set by generic_netlink_register: group i is first_group + i */
    generic_netlink_family_t          *next_by_name;
};

/* Assigns the family id (from 19, as Linux) and a block of multicast groups; 0 or -EEXIST, -ENOSPC. */
int  generic_netlink_register(generic_netlink_family_t *family);
void generic_netlink_unregister(generic_netlink_family_t *family);
/* A request on a NETLINK_GENERIC socket, dispatched by nlmsg_type to its family. */
int  generic_netlink_receive(const struct nlmsghdr *request, const netlink_sender_t *sender);
/* NETLINK_URELEASE: called when a bound NETLINK_GENERIC socket closes; the observer forwards it to the families. */
void generic_netlink_socket_released(uint32_t port_id);
void generic_netlink_set_release_observer(void (*observer)(uint32_t port_id));
