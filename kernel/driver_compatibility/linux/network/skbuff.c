/* kernel/driver_compatibility/linux/network/skbuff.c — sk_buff with linear data only (heads may be page fragments or pool pages); received page fragments are copied in (see docs/drivers/linux-driver-compatibility.md, "Networking"). */
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/jhash.h>
#include <net/checksum.h>
#include <net/dst.h>
#include <net/page_pool/helpers.h>

static void skb_data_reset(struct sk_buff *skb, u8 *data, unsigned int size)
{
    skb->head = data;
    skb->data = data;
    skb_reset_tail_pointer(skb);
    skb_set_end_offset(skb, size);
    skb->mac_header = (typeof(skb->mac_header))~0U;
    skb->transport_header = (typeof(skb->transport_header))~0U;
    struct skb_shared_info *shared = skb_shinfo(skb);
    memset(shared, 0, offsetof(struct skb_shared_info, dataref));
    atomic_set(&shared->dataref, 1);
}

struct sk_buff *__alloc_skb(unsigned int size, gfp_t flags, int skb_flags, int node)
{
    (void)skb_flags;
    (void)node;
    struct sk_buff *skb = kzalloc(sizeof(*skb), flags & ~__GFP_DMA);
    if (!skb)
        return NULL;
    size = SKB_DATA_ALIGN(size);
    u8 *data = kmalloc(size + SKB_DATA_ALIGN(sizeof(struct skb_shared_info)), flags & ~__GFP_DMA);
    if (!data) {
        kfree(skb);
        return NULL;
    }
    refcount_set(&skb->users, 1);
    skb->truesize = SKB_TRUESIZE(size);
    skb_data_reset(skb, data, size);
    return skb;
}

struct sk_buff *__netdev_alloc_skb(struct net_device *dev, unsigned int length, gfp_t flags)
{
    struct sk_buff *skb = __alloc_skb(length + NET_SKB_PAD, flags, 0, NUMA_NO_NODE);
    if (!skb)
        return NULL;
    skb_reserve(skb, NET_SKB_PAD);
    skb->dev = dev;
    return skb;
}

/* A page of a recycling skb goes back to its page pool; any other page just loses this reference. */
/* The data buffer comes from the caller (a page fragment when frag_size is set, else a kmalloc block). */
struct sk_buff *__build_skb(void *data, unsigned int frag_size)
{
    struct sk_buff *skb = kzalloc(sizeof(*skb), GFP_ATOMIC);
    if (!skb)
        return NULL;
    unsigned int size = (frag_size ?: ksize(data)) - SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
    refcount_set(&skb->users, 1);
    skb->truesize = SKB_TRUESIZE(size);
    skb_data_reset(skb, data, size);
    return skb;
}

struct sk_buff *build_skb(void *data, unsigned int frag_size)
{
    struct sk_buff *skb = __build_skb(data, frag_size);
    if (skb && frag_size)
        skb->head_frag = 1;
    return skb;
}

struct sk_buff *napi_build_skb(void *data, unsigned int frag_size)
{
    return build_skb(data, frag_size);
}

static void skb_page_release(const struct sk_buff *skb, struct page *page)
{
    if (skb->pp_recycle && page_pool_page_is_pp(page))
        page_pool_put_full_page(page->pp, page, false);
    else
        put_page(page);
}

static void skb_free_head(const struct sk_buff *skb)
{
    if (skb->head_frag)
        skb_page_release(skb, virt_to_head_page(skb->head));
    else
        kfree(skb->head);
}

static void skb_release_data(struct sk_buff *skb)
{
    if (skb->cloned && atomic_dec_return(&skb_shinfo(skb)->dataref))
        return;
    if (skb_has_frag_list(skb))
        kfree_skb_list(skb_shinfo(skb)->frag_list);
    skb_free_head(skb);
}

static void skb_free(struct sk_buff *skb)
{
    if (skb->destructor)
        skb->destructor(skb);
    skb_release_data(skb);
    kfree(skb);
}

void sk_skb_reason_drop(struct sock *socket, struct sk_buff *skb, enum skb_drop_reason reason)
{
    (void)socket;
    (void)reason;
    if (skb && skb_unref(skb))
        skb_free(skb);
}

void kfree_skb_list_reason(struct sk_buff *segments, enum skb_drop_reason reason)
{
    while (segments) {
        struct sk_buff *next = segments->next;
        sk_skb_reason_drop(NULL, segments, reason);
        segments = next;
    }
}

void dev_kfree_skb_any_reason(struct sk_buff *skb, enum skb_drop_reason reason)
{
    sk_skb_reason_drop(NULL, skb, reason);
}

void dev_kfree_skb_irq_reason(struct sk_buff *skb, enum skb_drop_reason reason)
{
    sk_skb_reason_drop(NULL, skb, reason);
}

void *skb_put(struct sk_buff *skb, unsigned int length)
{
    BUG_ON(skb->tail + length > skb->end);
    return __skb_put(skb, length);
}

void *skb_push(struct sk_buff *skb, unsigned int length)
{
    BUG_ON(skb->data - length < skb->head);
    return __skb_push(skb, length);
}

void *skb_pull(struct sk_buff *skb, unsigned int length)
{
    return skb_pull_inline(skb, length);
}

void *skb_pull_data(struct sk_buff *skb, size_t length)
{
    void *data = skb->data;
    if (skb->len < length)
        return NULL;
    skb_pull(skb, (unsigned int)length);
    return data;
}

void skb_trim(struct sk_buff *skb, unsigned int length)
{
    if (skb->len > length)
        __skb_trim(skb, length);
}

int ___pskb_trim(struct sk_buff *skb, unsigned int length)
{
    if (WARN_ON_ONCE(skb->data_len))
        return -EINVAL;
    __skb_trim(skb, length);
    return 0;
}

/* Only linear buffers exist, so there is never a tail to pull in. */
void *__pskb_pull_tail(struct sk_buff *skb, int delta)
{
    (void)delta;
    WARN_ON_ONCE(skb->data_len);
    return NULL;
}

int skb_copy_bits(const struct sk_buff *skb, int offset, void *to, int length)
{
    if (offset < -(int)skb_headroom(skb) || offset + length > (int)skb_headlen(skb))
        return -EFAULT;
    memcpy(to, skb->data + offset, length);
    return 0;
}

/* Header fields are offsets from head, so a copy with a different headroom moves them by the difference. */
static void skb_header_copy(struct sk_buff *copy, const struct sk_buff *original, int headroom_change)
{
    struct sk_buff saved = *copy;
    *copy = *original;
    copy->next = copy->prev = NULL;
    copy->sk = NULL;
    copy->destructor = NULL;
    copy->head = saved.head;
    copy->data = saved.data;
    copy->tail = saved.tail;
    copy->end = saved.end;
    copy->len = saved.len;
    copy->data_len = 0;
    copy->truesize = saved.truesize;
    copy->users = saved.users;
    copy->cloned = 0;
    copy->nohdr = 0;
    copy->head_frag = 0;
    copy->pp_recycle = 0;
    if (skb_mac_header_was_set(copy))
        copy->mac_header += headroom_change;
    copy->network_header += headroom_change;
    if (skb_transport_header_was_set(copy))
        copy->transport_header += headroom_change;
}

struct sk_buff *skb_copy_expand(const struct sk_buff *skb, int new_headroom, int new_tailroom, gfp_t flags)
{
    struct sk_buff *copy = __alloc_skb(new_headroom + skb->len + new_tailroom, flags, 0, NUMA_NO_NODE);
    if (!copy)
        return NULL;
    skb_reserve(copy, new_headroom);
    skb_put(copy, skb->len);
    if (skb_copy_bits(skb, 0, copy->data, skb->len)) {
        kfree_skb(copy);
        return NULL;
    }
    skb_header_copy(copy, skb, new_headroom - (int)skb_headroom(skb));
    return copy;
}

/* A deep copy: the shim's skbs share no pages, so "fclone" and the shared fragments of Linux do not apply. */
struct sk_buff *__pskb_copy_fclone(struct sk_buff *skb, int headroom, gfp_t flags, bool fclone)
{
    (void)fclone;
    return skb_copy_expand(skb, headroom, 0, flags);
}

struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t flags)
{
    return skb_copy_expand(skb, skb_headroom(skb), skb_tailroom(skb), flags);
}

struct sk_buff *skb_clone(struct sk_buff *skb, gfp_t flags)
{
    struct sk_buff *clone = kmalloc(sizeof(*clone), flags);
    if (!clone)
        return NULL;
    *clone = *skb;
    clone->next = clone->prev = NULL;
    clone->sk = NULL;
    clone->destructor = NULL;
    refcount_set(&clone->users, 1);
    clone->cloned = 1;
    clone->nohdr = 0;
    skb->cloned = 1;
    atomic_inc(&skb_shinfo(skb)->dataref);
    return clone;
}

/* Socket-owned clones report TX status to a socket; shim sockets do not exist, so there is never an owner. */
struct sk_buff *skb_clone_sk(struct sk_buff *skb)
{
    (void)skb;
    return NULL;
}

void skb_complete_wifi_ack(struct sk_buff *skb, bool acknowledged)
{
    (void)acknowledged;
    kfree_skb(skb);
}

int pskb_expand_head(struct sk_buff *skb, int new_headroom, int new_tailroom, gfp_t flags)
{
    unsigned int size = SKB_DATA_ALIGN(new_headroom + skb_end_offset(skb) + new_tailroom);
    u8 *data = kmalloc(size + SKB_DATA_ALIGN(sizeof(struct skb_shared_info)), flags);
    if (!data)
        return -ENOMEM;
    memcpy(data + new_headroom, skb->head, skb_tail_pointer(skb) - skb->head);
    struct skb_shared_info *old_shared = skb_shinfo(skb);
    struct skb_shared_info *new_shared = (struct skb_shared_info *)(data + size);
    memcpy(new_shared, old_shared, offsetof(struct skb_shared_info, frags));
    WARN_ON_ONCE(skb_has_frag_list(skb) && skb->cloned);   /* nothing here builds frag lists */
    old_shared->frag_list = NULL;
    skb_release_data(skb);
    long data_offset = skb->data - skb->head;
    skb->head = data;
    skb->data = data + new_headroom + data_offset;
    skb->tail += new_headroom;
    skb_set_end_offset(skb, size);
    if (skb_mac_header_was_set(skb))
        skb->mac_header += new_headroom;
    skb->network_header += new_headroom;
    if (skb_transport_header_was_set(skb))
        skb->transport_header += new_headroom;
    skb->cloned = 0;
    skb->nohdr = 0;
    skb->head_frag = 0;
    skb->pp_recycle = 0;
    atomic_set(&new_shared->dataref, 1);
    return 0;
}

/* Linear data only, so Linux's skb_linearize step is not needed. */
int __skb_pad(struct sk_buff *skb, int pad, bool free_on_error)
{
    int missing = max(pad - (int)skb_tailroom(skb), 0);
    int error = skb_cloned(skb) || missing ? pskb_expand_head(skb, 0, missing, GFP_ATOMIC) : 0;
    if (!error) {
        memset(skb->data + skb->len, 0, pad);
        return 0;
    }
    if (free_on_error)
        kfree_skb(skb);
    return error;
}

void napi_consume_skb(struct sk_buff *skb, int budget)
{
    (void)budget;
    sk_skb_reason_drop(NULL, skb, SKB_CONSUMED);
}

int skb_ensure_writable(struct sk_buff *skb, unsigned int write_length)
{
    if (write_length > skb->len)
        return -ENOMEM;
    if (!skb_cloned(skb) || skb_clone_writable(skb, write_length))
        return 0;
    return pskb_expand_head(skb, 0, 0, GFP_ATOMIC);
}

/* Linux keeps the page in the frame; here its bytes are copied and the page reference dropped. */
void skb_add_rx_frag_netmem(struct sk_buff *skb, int index, netmem_ref netmem, int offset, int size,
                            unsigned int truesize)
{
    (void)index;
    (void)truesize;
    struct page *page = netmem_to_page(netmem);
    if (skb_tailroom(skb) >= size || !pskb_expand_head(skb, 0, size - skb_tailroom(skb), GFP_ATOMIC))
        skb_put_data(skb, page_address(page) + offset, size);
    skb_page_release(skb, page);
}

void skb_queue_head(struct sk_buff_head *list, struct sk_buff *skb)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_queue_head(list, skb);
    spin_unlock_irqrestore(&list->lock, flags);
}

void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_queue_tail(list, skb);
    spin_unlock_irqrestore(&list->lock, flags);
}

struct sk_buff *skb_dequeue(struct sk_buff_head *list)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    struct sk_buff *skb = __skb_dequeue(list);
    spin_unlock_irqrestore(&list->lock, flags);
    return skb;
}

void skb_queue_purge_reason(struct sk_buff_head *list, enum skb_drop_reason reason)
{
    struct sk_buff *skb;
    while ((skb = skb_dequeue(list)))
        sk_skb_reason_drop(NULL, skb, reason);
}

void __skb_get_hash_net(const struct net *net, struct sk_buff *skb)
{
    (void)net;
    __skb_set_sw_hash(skb, jhash(skb->data, min(skb_headlen(skb), 32U), skb->protocol), false);
}

/* Frames reach mac80211 unsegmented and without checksum offload requests (no GSO, CHECKSUM_NONE). */
struct sk_buff *__skb_gso_segment(struct sk_buff *skb, netdev_features_t features, bool transmit_path)
{
    (void)skb;
    (void)features;
    (void)transmit_path;
    return ERR_PTR(-EPROTONOSUPPORT);
}

int skb_csum_hwoffload_help(struct sk_buff *skb, const netdev_features_t features)
{
    (void)skb;
    (void)features;
    WARN_ON_ONCE(1);
    return 0;
}

/* RFC 1071 one's-complement sum, as lib/checksum.c computes it. */
__wsum csum_partial(const void *buffer, int length, __wsum sum)
{
    const u8 *bytes = buffer;
    u64 total = (__force u32)sum;
    for (; length > 1; length -= 2, bytes += 2)
        total += (u32)bytes[0] | ((u32)bytes[1] << 8);
    if (length)
        total += bytes[0];
    while (total >> 32)
        total = (total & 0xffffffff) + (total >> 32);
    return (__force __wsum)total;
}

void dst_release(struct dst_entry *dst)
{
    WARN_ON_ONCE(dst);
}

void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_unlink(skb, list);
    spin_unlock_irqrestore(&list->lock, flags);
}
