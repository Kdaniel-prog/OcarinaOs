/* kernel/driver_compatibility/linux/network/netlink.c — generic netlink families on the kernel's NETLINK_GENERIC sockets: registration, doit and dumpit dispatch, delivery (see docs/drivers/linux-driver-compatibility.md, "Networking and Wi-Fi"). */
#include <net/genetlink.h>
#include <net/netlink.h>
#include <net/sock.h>
#include <linux/netlink.h>
#include <linux/notifier.h>
#include <linux/xarray.h>
#include <linux/mutex.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define COMMAND_COUNT 256   /* genlmsghdr.cmd is a u8 */

/* A family as the kernel's registry sees it, with the nlctrl operation list and an O(1) command table. */
struct registered_family {
    struct genl_family                      *family;
    linux_compatibility_generic_family_t     description;
    const char                             **group_names;
    linux_compatibility_generic_operation_t *operations;
    short                                    command_index[COMMAND_COUNT];   /* ops index, n_ops + small_ops index, or -1 */
};

/* One request on its way through genl_family_rcv_msg. */
struct generic_request {
    struct registered_family    *registration;
    struct sk_buff              *skb;
    const struct genl_split_ops *operation;
    struct netlink_ext_ack      *extack;
};

/* A dump in progress: Linux's netlink_callback plus what genl_start keeps for genl_dumpit and genl_done. */
struct generic_dump {
    struct netlink_callback   callback;
    struct genl_dumpit_info   information;
    struct registered_family *registration;
    struct sk_buff           *request;      /* holds callback.nlh and the requester's port */
    struct netlink_ext_ack    extack;
    int                       done_errno;   /* Linux dump_done_errno: > 0 while dumpit has more */
};

static DEFINE_XARRAY(registered_families);   /* by family id */
static DEFINE_MUTEX(generic_netlink_mutex);  /* Linux genl_mutex, for families without parallel_ops */
static RAW_NOTIFIER_HEAD(netlink_chain);
static struct sock generic_netlink_socket;   /* skb->sk of requests and replies, so sock_net() is init_net */

/* ── Registration ─────────────────────────────────────────────────────── */

/* nlctrl's view of one command (Linux ctrl_fill_info and genl_op_iter_next). */
static linux_compatibility_generic_operation_t operation_listing(const struct genl_family *family, const struct genl_ops *full)
{
    const struct nla_policy *policy = full->policy ? full->policy : family->policy;
    bool dump_validated = full->dumpit && !(full->validate & GENL_DONT_VALIDATE_DUMP);
    linux_compatibility_generic_operation_t listing = { full->cmd, full->flags };
    if (full->doit)
        listing.flags |= GENL_CMD_CAP_DO;
    if (full->dumpit)
        listing.flags |= GENL_CMD_CAP_DUMP;
    if (policy && (full->doit || dump_validated))
        listing.flags |= GENL_CMD_CAP_HASPOL;
    return listing;
}

/* Linux genl_op_from_full and genl_op_from_small: missing policy and maxattr come from the family. */
static void operation_full(const struct registered_family *registration, int index, struct genl_ops *full)
{
    const struct genl_family *family = registration->family;
    if (index < family->n_ops) {
        *full = family->ops[index];
    } else {
        const struct genl_small_ops *small = &family->small_ops[index - family->n_ops];
        *full = (struct genl_ops){ .doit = small->doit, .dumpit = small->dumpit, .cmd = small->cmd,
                                   .internal_flags = small->internal_flags, .flags = small->flags, .validate = small->validate };
    }
    if (!full->maxattr)
        full->maxattr = family->maxattr;
    if (!full->policy)
        full->policy = family->policy;
}

static void registration_describe(struct registered_family *registration)
{
    const struct genl_family *family = registration->family;
    unsigned int count = family->n_ops + family->n_small_ops;
    memset(registration->command_index, 0xFF, sizeof(registration->command_index));
    for (unsigned int index = count; index-- > 0;) {
        struct genl_ops full;
        operation_full(registration, (int)index, &full);
        registration->operations[index] = operation_listing(family, &full);
        registration->command_index[full.cmd] = (short)index;   // walking backwards, the first entry for a command wins
    }
    for (unsigned int group = 0; group < family->n_mcgrps; group++)
        registration->group_names[group] = family->mcgrps[group].name;
    registration->description = (linux_compatibility_generic_family_t){
        .name = family->name, .version = family->version, .header_size = family->hdrsize, .maximum_attribute = family->maxattr,
        .operations = registration->operations, .operation_count = count,
        .group_names = registration->group_names, .group_count = family->n_mcgrps, .family = registration,
    };
}

int genl_register_family(struct genl_family *family)
{
    if (family->n_split_ops)
        return -EOPNOTSUPP;   // no family built here uses split ops
    unsigned int count = family->n_ops + family->n_small_ops;
    struct registered_family *registration = kzalloc(sizeof(*registration) + family->n_mcgrps * sizeof(char *) +
                                                     count * sizeof(linux_compatibility_generic_operation_t), GFP_KERNEL);
    if (!registration)
        return -ENOMEM;
    registration->family = family;
    registration->group_names = (const char **)(registration + 1);
    registration->operations = (linux_compatibility_generic_operation_t *)(registration->group_names + family->n_mcgrps);
    registration_describe(registration);
    sock_net_set(&generic_netlink_socket, &init_net);
    init_net.genl_sock = &generic_netlink_socket;
    int error = linux_compatibility_generic_register(&registration->description);
    if (!error)
        error = xa_err(xa_store(&registered_families, registration->description.id, registration, GFP_KERNEL));
    if (error) {
        if (registration->description.registration)
            linux_compatibility_generic_unregister(&registration->description);
        kfree(registration);
        return error;
    }
    family->id = registration->description.id;
    family->mcgrp_offset = registration->description.first_group;
    printk(KERN_INFO "genetlink: family %s registered (id %u, %u multicast groups)\n", family->name, family->id,
           family->n_mcgrps);
    return 0;
}

int genl_unregister_family(const struct genl_family *family)
{
    struct registered_family *registration = xa_load(&registered_families, family->id);
    if (!registration || registration->family != family)
        return -ENOENT;
    xa_erase(&registered_families, family->id);
    linux_compatibility_generic_unregister(&registration->description);
    kfree(registration);
    return 0;
}

/* ── Requests (Linux genl_family_rcv_msg and its doit/dumpit halves) ── */

static void operation_lock(const struct genl_family *family)
{
    if (!family->parallel_ops)
        mutex_lock(&generic_netlink_mutex);
}

static void operation_unlock(const struct genl_family *family)
{
    if (!family->parallel_ops)
        mutex_unlock(&generic_netlink_mutex);
}

/* Linux genl_get_cmd_split: the do or dump half of a command; -EOPNOTSUPP when the family lacks it. */
static int operation_split(const struct registered_family *registration, u8 command, u8 mode, struct genl_split_ops *split)
{
    int index = registration->command_index[command];
    struct genl_ops full;
    if (index < 0)
        return -EOPNOTSUPP;
    operation_full(registration, index, &full);
    if ((mode & GENL_CMD_CAP_DO && !full.doit) || (mode & GENL_CMD_CAP_DUMP && !full.dumpit))
        return -EOPNOTSUPP;
    memset(split, 0, sizeof(*split));
    if (mode & GENL_CMD_CAP_DUMP) {
        split->start = full.start;
        split->dumpit = full.dumpit;
        split->done = full.done;
    } else {
        split->pre_doit = registration->family->pre_doit;
        split->doit = full.doit;
        split->post_doit = registration->family->post_doit;
    }
    if (!(mode & GENL_CMD_CAP_DUMP && full.validate & GENL_DONT_VALIDATE_DUMP)) {
        split->policy = full.policy;
        split->maxattr = full.maxattr;
    }
    split->cmd = full.cmd;
    split->internal_flags = full.internal_flags;
    split->flags = full.flags | mode;
    split->validate = full.validate;
    return 0;
}

/* Linux genl_family_rcv_msg_attrs_parse: NULL when the operation takes no attributes. */
static struct nlattr **attributes_parse(const struct generic_request *request, enum genl_validate_flags no_strict_flag)
{
    const struct genl_split_ops *operation = request->operation;
    enum netlink_validation validate = operation->validate & no_strict_flag ? NL_VALIDATE_LIBERAL : NL_VALIDATE_STRICT;
    if (!operation->maxattr)
        return NULL;
    struct nlattr **attributes = kmalloc_array(operation->maxattr + 1, sizeof(*attributes), GFP_KERNEL);
    if (!attributes)
        return ERR_PTR(-ENOMEM);
    int error = __nlmsg_parse(nlmsg_hdr(request->skb), GENL_HDRLEN + request->registration->family->hdrsize, attributes,
                              operation->maxattr, operation->policy, validate, request->extack);
    if (error) {
        kfree(attributes);
        return ERR_PTR(error);
    }
    return attributes;
}

static void information_fill(struct genl_info *information, const struct generic_request *request, struct nlattr **attributes)
{
    struct nlmsghdr *header = nlmsg_hdr(request->skb);
    *information = (struct genl_info){
        .snd_seq = header->nlmsg_seq, .snd_portid = NETLINK_CB(request->skb).portid, .family = request->registration->family,
        .nlhdr = header, .genlhdr = nlmsg_data(header), .attrs = attributes, .extack = request->extack,
    };
    genl_info_net_set(information, &init_net);
}

static int generic_doit(const struct generic_request *request)
{
    const struct genl_split_ops *operation = request->operation;
    const struct genl_family *family = request->registration->family;
    struct nlattr **attributes = attributes_parse(request, GENL_DONT_VALIDATE_STRICT);
    if (IS_ERR(attributes))
        return PTR_ERR(attributes);
    struct genl_info information;
    information_fill(&information, request, attributes);
    operation_lock(family);
    int error = operation->pre_doit ? operation->pre_doit(operation, request->skb, &information) : 0;
    if (!error) {
        error = operation->doit(request->skb, &information);
        if (operation->post_doit)
            operation->post_doit(operation, request->skb, &information);
    }
    operation_unlock(family);
    kfree(attributes);
    return error;
}

static void dump_done(struct generic_dump *dump)
{
    const struct genl_family *family = dump->registration->family;
    if (!dump->information.op.done)
        return;
    operation_lock(family);
    dump->information.op.done(&dump->callback);
    operation_unlock(family);
}

static void dump_free(struct generic_dump *dump)
{
    kfree(dump->information.info.attrs);
    kfree_skb(dump->request);
    kfree(dump);
}

/* Linux genl_start, then __netlink_dump_start; returns 1 once the kernel socket runs the dump. */
static int generic_dump_start(const struct generic_request *request)
{
    struct generic_dump *dump = kzalloc(sizeof(*dump), GFP_KERNEL);
    if (!dump)
        return -ENOMEM;
    struct generic_request parsing = *request;
    parsing.extack = &dump->extack;
    struct nlattr **attributes = attributes_parse(&parsing, GENL_DONT_VALIDATE_DUMP_STRICT);
    if (IS_ERR(attributes)) {
        kfree(dump);
        return PTR_ERR(attributes);
    }
    const struct genl_family *family = request->registration->family;
    dump->information.op = *request->operation;
    information_fill(&dump->information.info, &parsing, attributes);
    dump->callback = (struct netlink_callback){ .skb = request->skb, .nlh = nlmsg_hdr(request->skb), .data = &dump->information,
                                                .extack = &dump->extack };
    dump->registration = request->registration;
    dump->request = request->skb;
    dump->done_errno = INT_MAX;
    int error = 0;
    if (dump->information.op.start) {
        operation_lock(family);
        error = dump->information.op.start(&dump->callback);
        operation_unlock(family);
    }
    if (!error) {
        error = linux_compatibility_netlink_dump_start(NETLINK_CB(request->skb).portid, dump);
        if (error)
            dump_done(dump);
    }
    if (error) {
        dump->request = NULL;   // the caller still owns the request on failure
        dump_free(dump);
        return error;
    }
    return 1;
}

static int generic_receive(struct registered_family *registration, struct sk_buff *skb, bool privileged)
{
    const struct genl_family *family = registration->family;
    struct nlmsghdr *header = nlmsg_hdr(skb);
    struct genlmsghdr *generic_header = nlmsg_data(header);
    struct netlink_ext_ack extack = {};
    struct genl_split_ops operation;
    if (generic_header->cmd >= family->resv_start_op && generic_header->reserved)
        return -EINVAL;
    u8 mode = (header->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP ? GENL_CMD_CAP_DUMP : GENL_CMD_CAP_DO;
    if (operation_split(registration, generic_header->cmd, mode, &operation))
        return -EOPNOTSUPP;
    if ((operation.flags & (GENL_ADMIN_PERM | GENL_UNS_ADMIN_PERM)) && !privileged)
        return -EPERM;
    struct generic_request request = { registration, skb, &operation, &extack };
    return mode == GENL_CMD_CAP_DUMP ? generic_dump_start(&request) : generic_doit(&request);
}

/* Called by the bridge for a request on a NETLINK_GENERIC socket (the kernel checked the header lengths). */
int linux_compatibility_generic_receive(void *family, const linux_compatibility_netlink_request_t *request)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    struct sk_buff *skb = alloc_skb(request->length, GFP_KERNEL);
    int result = -ENOMEM;
    if (skb) {
        skb_put_data(skb, request->message, request->length);
        skb->sk = &generic_netlink_socket;
        NETLINK_CB(skb).portid = request->port_id;
        result = generic_receive(family, skb, request->privileged);
        if (result != 1)
            kfree_skb(skb);   // a running dump keeps its request
    }
    linux_compatibility_call_leave(task);
    return result;
}

/* Linux netlink_dump: one skb per call, NLMSG_DONE with the dumpit result once it stops returning more. */
static int dump_part(struct generic_dump *dump)
{
    const struct genl_family *family = dump->registration->family;
    struct sk_buff *skb = alloc_skb(max_t(u32, NLMSG_GOODSIZE, dump->callback.min_dump_alloc), GFP_KERNEL);
    if (!skb)
        return 0;
    skb->sk = &generic_netlink_socket;
    if (dump->done_errno > 0) {
        operation_lock(family);
        dump->done_errno = dump->information.op.dumpit(skb, &dump->callback);
        operation_unlock(family);
    }
    int more = dump->done_errno > 0 || skb_tailroom(skb) < nlmsg_total_size(sizeof(dump->done_errno));
    if (!more) {
        struct nlmsghdr *done = nlmsg_put(skb, NETLINK_CB(dump->request).portid, dump->callback.nlh->nlmsg_seq, NLMSG_DONE,
                                          sizeof(dump->done_errno), NLM_F_MULTI | dump->callback.answer_flags);
        memcpy(nlmsg_data(done), &dump->done_errno, sizeof(dump->done_errno));
    }
    if (skb->len)
        linux_compatibility_netlink_unicast(NETLINK_CB(dump->request).portid, skb->data, skb->len);
    kfree_skb(skb);
    return more;
}

int linux_compatibility_generic_dump_next(void *context)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return 0;
    int more = dump_part(context);
    linux_compatibility_call_leave(task);
    return more;
}

/* Linux genl_done: the family's done callback, then the parsed attributes and the request go. */
void linux_compatibility_generic_dump_finish(void *context)
{
    struct generic_dump *dump = context;
    struct task_struct *task = linux_compatibility_call_enter();
    if (task)
        dump_done(dump);
    dump_free(dump);
    if (task)
        linux_compatibility_call_leave(task);
}

/* ── Delivery to the kernel's sockets ─────────────────────────────────── */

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

int netlink_unicast(struct sock *sender, struct sk_buff *skb, __u32 port_id, int nonblock)
{
    (void)sender;
    (void)nonblock;
    int length = skb->len;
    int error = linux_compatibility_netlink_unicast(port_id, skb->data, skb->len);
    kfree_skb(skb);
    return error < 0 ? error : length;
}

/* The filter cannot see the receiving sockets here, so every member of the group gets the message. */
int netlink_broadcast_filtered(struct sock *sender, struct sk_buff *skb, __u32 port_id, __u32 group, gfp_t allocation,
                               netlink_filter_fn filter, void *filter_data)
{
    (void)sender;
    (void)allocation;
    (void)filter;
    (void)filter_data;
    int delivered = linux_compatibility_netlink_broadcast(group, port_id, skb->data, skb->len);
    kfree_skb(skb);
    return delivered ? 0 : -ESRCH;
}

int genlmsg_multicast_allns(const struct genl_family *family, struct sk_buff *skb, u32 port_id, unsigned int group)
{
    if (WARN_ON_ONCE(group >= family->n_mcgrps)) {
        nlmsg_free(skb);
        return -EINVAL;
    }
    return netlink_broadcast_filtered(NULL, skb, port_id, family->mcgrp_offset + group, GFP_KERNEL, NULL, NULL);
}

/* Linux nlmsg_notify: the group gets the message; with NLM_F_ECHO the requester gets its own copy instead. */
void genl_notify(const struct genl_family *family, struct sk_buff *skb, struct genl_info *information, u32 group,
                 gfp_t flags)
{
    (void)flags;
    bool report = information->nlhdr && (information->nlhdr->nlmsg_flags & NLM_F_ECHO);
    linux_compatibility_netlink_broadcast(family->mcgrp_offset + group, report ? information->snd_portid : 0, skb->data, skb->len);
    if (report)
        linux_compatibility_netlink_unicast(information->snd_portid, skb->data, skb->len);
    nlmsg_free(skb);
}

/* ── NETLINK_URELEASE (nl80211 drops what a closed socket owned) ────── */

int netlink_register_notifier(struct notifier_block *block)
{
    return raw_notifier_chain_register(&netlink_chain, block);
}

int netlink_unregister_notifier(struct notifier_block *block)
{
    return raw_notifier_chain_unregister(&netlink_chain, block);
}

void linux_compatibility_netlink_released(unsigned int port_id)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return;
    struct netlink_notify notify = { .net = &init_net, .portid = port_id, .protocol = NETLINK_GENERIC };
    raw_notifier_call_chain(&netlink_chain, NETLINK_URELEASE, &notify);
    linux_compatibility_call_leave(task);
}

void do_trace_netlink_extack(const char *message)
{
    (void)message;
}
