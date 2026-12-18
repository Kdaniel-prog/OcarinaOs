/* kernel/driver_compatibility/linux/network/netdevice.c — net_device lifecycle, rtnl, notifiers and the one network namespace (see docs/drivers/linux-driver-compatibility.md, "Networking"). */
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/rtnetlink.h>
#include <linux/notifier.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/random.h>
#include <net/net_namespace.h>
#include <net/netns/generic.h>
#include <net/gro.h>
#include <net/pkt_sched.h>
#include <net/dropreason.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define NETWORK_GENERIC_SLOTS 16
#define FIRST_PERNET_ID       (sizeof(struct net_generic) / sizeof(void *))

/* The device address lives in front of the net_device, whose private area must stay at the end. */
struct shim_net_device {
    unsigned char     address[MAX_ADDR_LEN];
    void             *ocarina_interface;   /* kernel/net interface of an Ethernet-framed netdev */
    struct net_device device;
};

struct net init_net;
LIST_HEAD(net_namespace_list);
const struct kobj_ns_type_operations net_ns_type_operations;
static DEFINE_MUTEX(rtnl_mutex);
static RAW_NOTIFIER_HEAD(netdevice_chain);
static DEFINE_XARRAY(netdevs_by_index);
static unsigned int next_pernet_id = FIRST_PERNET_ID;

void linux_compatibility_network_initialize(void)
{
    INIT_LIST_HEAD(&init_net.dev_base_head);
    init_net.gen = kzalloc(struct_size(init_net.gen, ptr, NETWORK_GENERIC_SLOTS), GFP_KERNEL);
    BUG_ON(!init_net.gen);
    list_add_tail(&init_net.list, &net_namespace_list);
}

void rtnl_lock(void)
{
    mutex_lock(&rtnl_mutex);
}

void rtnl_unlock(void)
{
    mutex_unlock(&rtnl_mutex);
}

int rtnl_is_locked(void)
{
    return mutex_is_locked(&rtnl_mutex);
}

/* Log lines from Linux network code are rare here; none is suppressed. */
int net_ratelimit(void)
{
    return 1;
}

void synchronize_net(void)
{
}

int register_pernet_device(struct pernet_operations *operations)
{
    if (operations->id) {
        if (next_pernet_id >= NETWORK_GENERIC_SLOTS)
            return -ENOSPC;
        *operations->id = next_pernet_id++;
        if (operations->size) {
            void *data = kzalloc(operations->size, GFP_KERNEL);
            if (!data)
                return -ENOMEM;
            init_net.gen->ptr[*operations->id] = data;
        }
    }
    return operations->init ? operations->init(&init_net) : 0;
}

void unregister_pernet_device(struct pernet_operations *operations)
{
    if (operations->pre_exit)
        operations->pre_exit(&init_net);
    if (operations->exit)
        operations->exit(&init_net);
    if (operations->id && operations->size) {
        kfree(init_net.gen->ptr[*operations->id]);
        init_net.gen->ptr[*operations->id] = NULL;
    }
}

/* One network namespace exists, so nothing can move between namespaces. */
struct net *get_net_ns_by_pid(pid_t pid)
{
    (void)pid;
    return ERR_PTR(-ESRCH);
}

int dev_change_net_namespace(struct net_device *dev, struct net *net, const char *pattern)
{
    (void)dev;
    (void)net;
    (void)pattern;
    return -EOPNOTSUPP;
}

int call_netdevice_notifiers(unsigned long event, struct net_device *dev)
{
    struct netdev_notifier_info information = { .dev = dev };
    return raw_notifier_call_chain(&netdevice_chain, event, &information);
}

int register_netdevice_notifier(struct notifier_block *block)
{
    struct net_device *dev;
    rtnl_lock();
    int error = raw_notifier_chain_register(&netdevice_chain, block);
    if (!error) {
        for_each_netdev(&init_net, dev) {
            struct netdev_notifier_info information = { .dev = dev };
            block->notifier_call(block, NETDEV_REGISTER, &information);
            if (dev->flags & IFF_UP)
                block->notifier_call(block, NETDEV_UP, &information);
        }
    }
    rtnl_unlock();
    return error;
}

int unregister_netdevice_notifier(struct notifier_block *block)
{
    rtnl_lock();
    int error = raw_notifier_chain_unregister(&netdevice_chain, block);
    rtnl_unlock();
    return error;
}

struct net_device *alloc_netdev_mqs(int private_size, const char *name, unsigned char name_assign_type,
                                    void (*setup)(struct net_device *dev), unsigned int transmit_queues,
                                    unsigned int receive_queues)
{
    (void)receive_queues;
    struct shim_net_device *shim = kzalloc(struct_size(shim, device.priv, private_size), GFP_KERNEL);
    if (!shim)
        return NULL;
    struct net_device *dev = &shim->device;
    dev->priv_len = private_size;
    dev->_tx = kcalloc(transmit_queues, sizeof(*dev->_tx), GFP_KERNEL);
    if (!dev->_tx) {
        kfree(shim);
        return NULL;
    }
    for (unsigned int queue = 0; queue < transmit_queues; queue++)
        dev->_tx[queue].dev = dev;
    dev->num_tx_queues = dev->real_num_tx_queues = transmit_queues;
    dev->dev_addr = shim->address;
    refcount_set(&dev->dev_refcnt, 1);
    INIT_LIST_HEAD(&dev->dev_list);
    INIT_LIST_HEAD(&dev->unreg_list);
    INIT_LIST_HEAD(&dev->napi_list);
    __hw_addr_init(&dev->uc);
    __hw_addr_init(&dev->mc);
    __hw_addr_init(&dev->dev_addrs);
    dev->name_assign_type = name_assign_type;
    dev->reg_state = NETREG_UNINITIALIZED;
    strscpy(dev->name, name, sizeof(dev->name));
    setup(dev);
    return dev;
}

void free_netdev(struct net_device *dev)
{
    free_percpu(dev->lstats);   // one union for every statistics type
    kfree(dev->_tx);
    kfree(container_of(dev, struct shim_net_device, device));
}

static bool netdev_name_taken(const char *name)
{
    struct net_device *dev;
    for_each_netdev(&init_net, dev)
        if (!strcmp(dev->name, name))
            return true;
    return false;
}

int dev_alloc_name(struct net_device *dev, const char *pattern)
{
    char candidate[IFNAMSIZ];
    for (int number = 0; number < 100; number++) {
        snprintf(candidate, sizeof(candidate), pattern, number);
        if (!netdev_name_taken(candidate)) {
            strscpy(dev->name, candidate, sizeof(dev->name));
            return number;
        }
    }
    return -ENFILE;
}

/* The ifindex comes from kernel/net, so kernel and shim interfaces share one index space. */
static int netdev_index_assign(struct net_device *dev)
{
    struct shim_net_device *shim = container_of(dev, struct shim_net_device, device);
    if (dev->type == ARPHRD_ETHER) {
        shim->ocarina_interface = linux_compatibility_network_register(dev->dev_addr, dev, dev->name);
        dev->ifindex = shim->ocarina_interface ? linux_compatibility_network_index(shim->ocarina_interface) : -1;
    } else {
        dev->ifindex = linux_compatibility_network_index_allocate();
    }
    if (dev->ifindex < 0)
        return -EBUSY;   // Linux dev_index_reserve when the index space is full
    int error = xa_err(xa_store(&netdevs_by_index, dev->ifindex, dev, GFP_KERNEL));
    if (error && shim->ocarina_interface) {
        linux_compatibility_network_unregister(shim->ocarina_interface);
        shim->ocarina_interface = NULL;
    }
    return error;
}

static void netdev_index_release(struct net_device *dev)
{
    struct shim_net_device *shim = container_of(dev, struct shim_net_device, device);
    if (shim->ocarina_interface)
        linux_compatibility_network_unregister(shim->ocarina_interface);
    shim->ocarina_interface = NULL;
    xa_erase(&netdevs_by_index, dev->ifindex);
}

/* The per-CPU statistics the driver asked for, as register_netdevice allocates them (net/core/dev.c). */
static int netdev_alloc_statistics(struct net_device *dev)
{
    switch (dev->pcpu_stat_type) {
    case NETDEV_PCPU_STAT_NONE:
        return 0;
    case NETDEV_PCPU_STAT_LSTATS:
        dev->lstats = netdev_alloc_pcpu_stats(struct pcpu_lstats);
        break;
    case NETDEV_PCPU_STAT_TSTATS:
        dev->tstats = netdev_alloc_pcpu_stats(struct pcpu_sw_netstats);
        break;
    case NETDEV_PCPU_STAT_DSTATS:
        dev->dstats = netdev_alloc_pcpu_stats(struct pcpu_dstats);
        break;
    default:
        return -EINVAL;
    }
    return dev->lstats ? 0 : -ENOMEM;
}

int register_netdevice(struct net_device *dev)
{
    if (strchr(dev->name, '%')) {
        int error = dev_alloc_name(dev, dev->name);
        if (error < 0)
            return error;
    } else if (netdev_name_taken(dev->name)) {
        return -EEXIST;
    }
    if (dev->netdev_ops->ndo_init) {
        int error = dev->netdev_ops->ndo_init(dev);
        if (error)
            return error;
    }
    int error = netdev_alloc_statistics(dev);   // free_netdev frees them, also after a failed registration
    if (!error)
        error = netdev_index_assign(dev);
    if (!error) {
        error = notifier_to_errno(call_netdevice_notifiers(NETDEV_POST_INIT, dev));   // cfg80211 sets wdev->netdev here
        if (error)
            netdev_index_release(dev);
    }
    if (error) {
        if (dev->netdev_ops->ndo_uninit)
            dev->netdev_ops->ndo_uninit(dev);
        return error;
    }
    set_bit(__LINK_STATE_PRESENT, &dev->state);
    dev->reg_state = NETREG_REGISTERED;
    list_add_tail(&dev->dev_list, &init_net.dev_base_head);
    call_netdevice_notifiers(NETDEV_REGISTER, dev);
    printk(KERN_INFO "net %s: registered (ifindex %d, %pM)\n", dev->name, dev->ifindex, dev->dev_addr);
    return 0;
}

/* kernel/net mirrors IFF_UP, which userspace reads and sets through rtnetlink and SIOCSIFFLAGS. */
static void netdev_administrative_report(struct net_device *dev)
{
    void *interface = container_of(dev, struct shim_net_device, device)->ocarina_interface;
    if (interface)
        linux_compatibility_network_set_administrative(interface, !!(dev->flags & IFF_UP));
    linux_compatibility_network_link_changed();
}

/* Linux __dev_open without netpoll and qdiscs. */
int dev_open(struct net_device *dev, struct netlink_ext_ack *extack)
{
    const struct net_device_ops *operations = dev->netdev_ops;
    struct netdev_notifier_info information = { .dev = dev, .extack = extack };
    ASSERT_RTNL();
    if (dev->flags & IFF_UP)
        return 0;
    if (!netif_device_present(dev))
        return -ENODEV;
    int error = notifier_to_errno(raw_notifier_call_chain(&netdevice_chain, NETDEV_PRE_UP, &information));
    if (error)
        return error;
    set_bit(__LINK_STATE_START, &dev->state);
    if (operations->ndo_validate_addr)
        error = operations->ndo_validate_addr(dev);
    if (!error && operations->ndo_open)
        error = operations->ndo_open(dev);
    if (error) {
        clear_bit(__LINK_STATE_START, &dev->state);
        return error;
    }
    dev->flags |= IFF_UP;
    if (operations->ndo_set_rx_mode)
        operations->ndo_set_rx_mode(dev);
    call_netdevice_notifiers(NETDEV_UP, dev);
    netdev_administrative_report(dev);
    return 0;
}

void dev_close(struct net_device *dev)
{
    if (!(dev->flags & IFF_UP))
        return;
    call_netdevice_notifiers(NETDEV_GOING_DOWN, dev);
    clear_bit(__LINK_STATE_START, &dev->state);
    if (dev->netdev_ops->ndo_stop)
        dev->netdev_ops->ndo_stop(dev);
    dev->flags &= ~IFF_UP;
    call_netdevice_notifiers(NETDEV_DOWN, dev);
    netdev_administrative_report(dev);
}

/* Called by the bridge when userspace sets IFF_UP on a shim interface; the device is looked up again, it may be gone. */
int linux_compatibility_network_open(int interface_index, int up)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    rtnl_lock();
    struct net_device *dev = __dev_get_by_index(&init_net, interface_index);
    int error = dev ? 0 : -ENODEV;
    if (dev && up)
        error = dev_open(dev, NULL);
    else if (dev)
        dev_close(dev);
    rtnl_unlock();
    linux_compatibility_call_leave(task);
    return error;
}

static void netdev_unregister_now(struct net_device *dev)
{
    dev_close(dev);
    call_netdevice_notifiers(NETDEV_UNREGISTER, dev);
    netdev_index_release(dev);
    list_del_init(&dev->dev_list);
    dev->reg_state = NETREG_UNREGISTERED;
    if (dev->netdev_ops->ndo_uninit)
        dev->netdev_ops->ndo_uninit(dev);
    if (dev->priv_destructor)
        dev->priv_destructor(dev);
    if (dev->needs_free_netdev)
        free_netdev(dev);
}

void unregister_netdevice_queue(struct net_device *dev, struct list_head *head)
{
    if (head)
        list_move_tail(&dev->unreg_list, head);
    else
        netdev_unregister_now(dev);
}

void unregister_netdevice_many(struct list_head *head)
{
    struct net_device *dev, *next;
    list_for_each_entry_safe(dev, next, head, unreg_list) {
        list_del_init(&dev->unreg_list);
        netdev_unregister_now(dev);
    }
}

void unregister_netdev(struct net_device *dev)
{
    rtnl_lock();
    unregister_netdevice_queue(dev, NULL);
    rtnl_unlock();
}

struct net_device *__dev_get_by_index(struct net *net, int interface_index)
{
    (void)net;   // init_net is the only namespace
    return interface_index > 0 ? xa_load(&netdevs_by_index, interface_index) : NULL;
}

struct net_device *dev_get_by_index(struct net *net, int interface_index)
{
    struct net_device *dev = __dev_get_by_index(net, interface_index);
    dev_hold(dev);
    return dev;
}

void dev_addr_mod(struct net_device *dev, unsigned int offset, const void *address, size_t length)
{
    memcpy((unsigned char *)dev->dev_addr + offset, address, length);
    memcpy(dev->dev_addr_shadow + offset, address, length);
}

/* Multicast and unicast filter lists stay empty: nothing in OcarinaOs joins a multicast group on a Linux netdev yet. */
void __hw_addr_init(struct netdev_hw_addr_list *list)
{
    INIT_LIST_HEAD(&list->list);
    list->count = 0;
    list->tree = RB_ROOT;
}

int __hw_addr_sync(struct netdev_hw_addr_list *to, struct netdev_hw_addr_list *from, int address_length)
{
    (void)address_length;
    WARN_ON_ONCE(from->count);
    (void)to;
    return 0;
}

void __hw_addr_unsync(struct netdev_hw_addr_list *to, struct netdev_hw_addr_list *from, int address_length)
{
    (void)to;
    (void)from;
    (void)address_length;
}

void ether_setup(struct net_device *dev)
{
    dev->type = ARPHRD_ETHER;
    dev->hard_header_len = ETH_HLEN;
    dev->min_header_len = ETH_HLEN;
    dev->mtu = ETH_DATA_LEN;
    dev->min_mtu = ETH_MIN_MTU;
    dev->max_mtu = ETH_DATA_LEN;
    dev->addr_len = ETH_ALEN;
    dev->tx_queue_len = DEFAULT_TX_QUEUE_LEN;
    dev->flags = IFF_BROADCAST | IFF_MULTICAST;
    dev->priv_flags |= IFF_TX_SKB_SHARING;
    eth_broadcast_addr(dev->broadcast);
}

__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev)
{
    skb->dev = dev;
    skb_reset_mac_header(skb);
    const struct ethhdr *header = (const struct ethhdr *)skb->data;
    skb_pull_inline(skb, ETH_HLEN);
    if (is_multicast_ether_addr(header->h_dest))
        skb->pkt_type = ether_addr_equal(header->h_dest, dev->broadcast) ? PACKET_BROADCAST : PACKET_MULTICAST;
    else if (!ether_addr_equal(header->h_dest, dev->dev_addr))
        skb->pkt_type = PACKET_OTHERHOST;
    if (eth_proto_is_802_3(header->h_proto))
        return header->h_proto;
    return htons(ETH_P_802_2);
}

int eth_mac_addr(struct net_device *dev, void *pointer)
{
    struct sockaddr *address = pointer;
    if (!is_valid_ether_addr((const u8 *)address->sa_data))
        return -EADDRNOTAVAIL;
    eth_hw_addr_set(dev, (const u8 *)address->sa_data);
    return 0;
}

int eth_validate_addr(struct net_device *dev)
{
    return is_valid_ether_addr(dev->dev_addr) ? 0 : -EADDRNOTAVAIL;
}

u32 ethtool_op_get_link(struct net_device *dev)
{
    return netif_carrier_ok(dev);
}

void netdev_set_default_ethtool_ops(struct net_device *dev, const struct ethtool_ops *operations)
{
    if (!dev->ethtool_ops)
        dev->ethtool_ops = operations;
}

void netif_carrier_on(struct net_device *dev)
{
    if (test_and_clear_bit(__LINK_STATE_NOCARRIER, &dev->state)) {
        printk(KERN_INFO "net %s: carrier on\n", dev->name);
        linux_compatibility_network_link_changed();
    }
}

void netif_carrier_off(struct net_device *dev)
{
    if (!test_and_set_bit(__LINK_STATE_NOCARRIER, &dev->state)) {
        printk(KERN_INFO "net %s: carrier off\n", dev->name);
        linux_compatibility_network_link_changed();
    }
}

int __dev_queue_xmit(struct sk_buff *skb, struct net_device *subordinate)
{
    (void)subordinate;
    struct net_device *dev = skb->dev;
    const struct net_device_ops *operations = dev->netdev_ops;
    if (!(dev->flags & IFF_UP)) {
        kfree_skb(skb);
        return -ENETDOWN;
    }
    if (operations->ndo_select_queue)
        skb_set_queue_mapping(skb, operations->ndo_select_queue(dev, skb, NULL));
    local_bh_disable();   // drivers transmit in softirq context, as under Linux rcu_read_lock_bh()
    netdev_tx_t result = operations->ndo_start_xmit(skb, dev);
    local_bh_enable();
    if (result == NETDEV_TX_BUSY) {
        // A device without a qdisc that asks to requeue loses the frame, as in Linux __dev_queue_xmit.
        kfree_skb(skb);
        return -ENETDOWN;
    }
    return result;
}

/* Received frames go to the OcarinaOs network stack with their Ethernet header, which eth_type_trans() pulled. */
int netif_receive_skb(struct sk_buff *skb)
{
    void *interface = container_of(skb->dev, struct shim_net_device, device)->ocarina_interface;
    int result = NET_RX_DROP;
    if (interface && skb_mac_header_was_set(skb)) {
        linux_compatibility_network_receive(interface, skb_mac_header(skb), skb->len - skb_mac_offset(skb));
        result = NET_RX_SUCCESS;
    }
    kfree_skb(skb);
    return result;
}

/* Called by the bridge when the OcarinaOs network stack sends a frame on a Linux netdev. */
int linux_compatibility_network_transmit(void *netdev, const void *frame, unsigned int length)
{
    struct net_device *dev = netdev;
    if (length < ETH_HLEN || !netif_running(dev))
        return -ENETDOWN;
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    struct sk_buff *skb = netdev_alloc_skb(dev, LL_RESERVED_SPACE(dev) + length);
    if (!skb) {
        linux_compatibility_call_leave(task);
        return -ENOMEM;
    }
    skb_reserve(skb, LL_RESERVED_SPACE(dev));
    skb_put_data(skb, frame, length);
    skb_reset_mac_header(skb);
    skb_set_network_header(skb, ETH_HLEN);
    skb->protocol = eth_hdr(skb)->h_proto;
    skb->dev = dev;
    dev_queue_xmit(skb);   // the skb is consumed either way; drops are the device's to count
    linux_compatibility_call_leave(task);
    return 0;
}

int linux_compatibility_network_link_up(void *netdev)
{
    struct net_device *dev = netdev;
    return netif_running(dev) && netif_carrier_ok(dev);
}

int netif_rx(struct sk_buff *skb)
{
    return netif_receive_skb(skb);
}

void netif_receive_skb_list(struct list_head *head)
{
    struct sk_buff *skb, *next;
    list_for_each_entry_safe(skb, next, head, list) {
        skb_list_del_init(skb);
        netif_receive_skb(skb);
    }
}

gro_result_t gro_receive_skb(struct gro_node *gro, struct sk_buff *skb)
{
    (void)gro;
    netif_receive_skb(skb);
    return GRO_NORMAL;
}

void drop_reasons_register_subsys(enum skb_drop_reason_subsys subsystem, const struct drop_reason_list *list)
{
    (void)subsystem;
    (void)list;
}

void drop_reasons_unregister_subsys(enum skb_drop_reason_subsys subsystem)
{
    (void)subsystem;
}

void netdev_info(const struct net_device *dev, const char *format, ...)
{
    struct va_format message = { .fmt = format };
    va_list arguments;
    va_start(arguments, format);
    message.va = &arguments;
    printk(KERN_INFO "net %s: %pV", dev->name, &message);
    va_end(arguments);
}

void netdev_err(const struct net_device *dev, const char *format, ...)
{
    struct va_format message = { .fmt = format };
    va_list arguments;
    va_start(arguments, format);
    message.va = &arguments;
    printk(KERN_ERR "net %s: %pV", dev->name, &message);
    va_end(arguments);
}

/* Suspend and resume of the device behind a netdev, as in net/core/dev.c (no transmit watchdog here). */
void netif_device_detach(struct net_device *dev)
{
    if (test_and_clear_bit(__LINK_STATE_PRESENT, &dev->state) && netif_running(dev))
        netif_tx_stop_all_queues(dev);
}

void netif_device_attach(struct net_device *dev)
{
    if (!test_and_set_bit(__LINK_STATE_PRESENT, &dev->state) && netif_running(dev))
        netif_tx_wake_all_queues(dev);
}

/* Devices have no qdisc here, so waking a queue only lets the stack hand it frames again. */
void netif_tx_wake_queue(struct netdev_queue *dev_queue)
{
    clear_bit(__QUEUE_STATE_DRV_XOFF, &dev_queue->state);
}

void netif_tx_stop_all_queues(struct net_device *dev)
{
    for (unsigned int index = 0; index < dev->num_tx_queues; index++)
        netif_tx_stop_queue(netdev_get_tx_queue(dev, index));
}

/* The key is random per boot and shared by every device, as in Linux. */
u8 netdev_rss_key[NETDEV_RSS_KEY_LEN] __read_mostly;

void netdev_rss_key_fill(void *buffer, size_t length)
{
    static bool seeded;
    BUG_ON(length > sizeof(netdev_rss_key));
    if (!seeded) {
        get_random_bytes(netdev_rss_key, sizeof(netdev_rss_key));
        seeded = true;
    }
    memcpy(buffer, netdev_rss_key, length);
}
