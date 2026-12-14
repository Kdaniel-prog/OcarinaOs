/* kernel/linux_compatibility/netlink.c — generic netlink family registry; no netlink socket exists yet, so messages are dropped (see docs/drivers/linux-driver-compatibility.md, "Wi-Fi"). */
#include <net/genetlink.h>
#include <net/netlink.h>
#include <linux/netlink.h>
#include <linux/list.h>
#include "internal.h"

#define FIRST_MULTICAST_GROUP 2   /* group 1 belongs to the nlctrl family, as in net/netlink/genetlink.c */

struct registered_family {
    struct genl_family *family;
    struct list_head    entry;
};

static LIST_HEAD(registered_families);
static u16 next_family_id = GENL_START_ALLOC;
static unsigned int next_multicast_group = FIRST_MULTICAST_GROUP;

int genl_register_family(struct genl_family *family)
{
    struct registered_family *registration = kzalloc(sizeof(*registration), GFP_KERNEL);
    if (!registration)
        return -ENOMEM;
    registration->family = family;
    family->id = next_family_id++;
    family->mcgrp_offset = next_multicast_group;
    next_multicast_group += family->n_mcgrps;
    list_add_tail(&registration->entry, &registered_families);
    printk(KERN_INFO "genetlink: family %s registered (id %u, %u multicast groups)\n", family->name, family->id,
           family->n_mcgrps);
    return 0;
}

int genl_unregister_family(const struct genl_family *family)
{
    struct registered_family *registration;
    list_for_each_entry(registration, &registered_families, entry) {
        if (registration->family == family) {
            list_del(&registration->entry);
            kfree(registration);
            return 0;
        }
    }
    return -ENOENT;
}

struct nlmsghdr *__nlmsg_put(struct sk_buff *skb, u32 port_id, u32 sequence, int type, int length, int flags)
{
    struct nlmsghdr *header = skb_put(skb, nlmsg_total_size(length));
    header->nlmsg_type = type;
    header->nlmsg_len = nlmsg_msg_size(length);
    header->nlmsg_flags = flags;
    header->nlmsg_pid = port_id;
    header->nlmsg_seq = sequence;
    memset(nlmsg_data(header) + length, 0, NLMSG_ALIGN(length) - length);
    return header;
}

void *genlmsg_put(struct sk_buff *skb, u32 port_id, u32 sequence, const struct genl_family *family, int flags, u8 command)
{
    struct nlmsghdr *header = nlmsg_put(skb, port_id, sequence, family->id, GENL_HDRLEN + family->hdrsize, flags);
    if (!header)
        return NULL;
    struct genlmsghdr *generic_header = nlmsg_data(header);
    generic_header->cmd = command;
    generic_header->version = family->version;
    generic_header->reserved = 0;
    return (char *)generic_header + GENL_HDRLEN;
}

/* Every delivery path ends here until AF_NETLINK sockets exist: nobody listens, so the message is consumed. */
static int netlink_deliver_nowhere(struct sk_buff *skb, int error)
{
    nlmsg_free(skb);
    return error;
}

void genl_notify(const struct genl_family *family, struct sk_buff *skb, struct genl_info *information, u32 group,
                 gfp_t flags)
{
    (void)family;
    (void)information;
    (void)group;
    (void)flags;
    netlink_deliver_nowhere(skb, 0);
}

int genlmsg_multicast_allns(const struct genl_family *family, struct sk_buff *skb, u32 port_id, unsigned int group)
{
    (void)family;
    (void)port_id;
    (void)group;
    return netlink_deliver_nowhere(skb, -ESRCH);
}

int netlink_unicast(struct sock *sender, struct sk_buff *skb, __u32 port_id, int nonblock)
{
    (void)sender;
    (void)port_id;
    (void)nonblock;
    return netlink_deliver_nowhere(skb, -ECONNREFUSED);
}

int netlink_broadcast_filtered(struct sock *sender, struct sk_buff *skb, __u32 port_id, __u32 group, gfp_t allocation,
                               netlink_filter_fn filter, void *filter_data)
{
    (void)sender;
    (void)port_id;
    (void)group;
    (void)allocation;
    (void)filter;
    (void)filter_data;
    return netlink_deliver_nowhere(skb, -ESRCH);
}

/* NETLINK_URELEASE is sent when a socket closes; with no sockets there is nothing to report. */
int netlink_register_notifier(struct notifier_block *block)
{
    (void)block;
    return 0;
}

int netlink_unregister_notifier(struct notifier_block *block)
{
    (void)block;
    return 0;
}

void do_trace_netlink_extack(const char *message)
{
    (void)message;
}
