/* kernel/driver_compatibility/linux/network/socket/socket.c — the Linux socket core for families in the shim (AF_BLUETOOTH): struct socket and sock, datagram queues and the bridge entry points of every socket call (see docs/drivers/bluetooth.md, "Sockets"). */
#include <linux/net.h>
#include <linux/file.h>
#include <linux/file_ref.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/sched/signal.h>
#include <net/sock.h>
#include "driver_compatibility/linux/device_bridge.h"
#include "driver_compatibility/linux/internal.h"
#include "driver_compatibility/linux/system_call/call.h"
#include "driver_compatibility/linux/system_call/poll_forward.h"
#include "driver_compatibility/linux/system_call/user_access.h"

#define SOCKET_BUFFER_MAXIMUM 212992   /* net.core.rmem_max and wmem_max */
#define SOCKET_BACKLOG_MAXIMUM 4096    /* net.core.somaxconn */

struct shim_socket {
    struct socket       socket;
    struct file         file;       /* f_ref counts the descriptor's reference and in-kernel ones (HIDP) */
    struct poll_forward forward;
};

static const struct net_proto_family __rcu *families[NPROTO];

/* ── Families and protocols ───────────────────────────────────────────────────────────────────────── */

int sock_register(const struct net_proto_family *family)
{
    if (family->family < 0 || family->family >= NPROTO)
        return -ENOBUFS;
    if (families[family->family])
        return -EEXIST;
    families[family->family] = family;
    pr_info("NET: Registered PF_%d protocol family\n", family->family);
    return 0;
}

void sock_unregister(int family)
{
    families[family] = NULL;
}

int proto_register(struct proto *protocol, int alloc_slab)
{
    (void)protocol;
    (void)alloc_slab;   // objects come from kmalloc
    return 0;
}

void proto_unregister(struct proto *protocol)
{
    (void)protocol;
}

int linux_compatibility_socket_family_present(int domain)
{
    return domain >= 0 && domain < NPROTO && families[domain];
}

/* ── Socket objects and their file references ─────────────────────────────────────────────────────── */

static struct shim_socket *shim_socket_of(struct socket *socket)
{
    return container_of(socket, struct shim_socket, socket);
}

static struct shim_socket *shim_socket_allocate(short type, void *poll_queue)
{
    struct shim_socket *shim = kzalloc(sizeof(*shim), GFP_KERNEL);
    if (!shim)
        return NULL;
    shim->socket.type = type;
    shim->socket.state = SS_UNCONNECTED;
    shim->socket.file = &shim->file;
    init_waitqueue_head(&shim->socket.wq.wait);
    file_ref_init(&shim->file.f_ref, 1);
    shim->file.private_data = &shim->socket;
    shim->file.f_mode = FMODE_READ | FMODE_WRITE;
    poll_forward_initialize(&shim->forward, poll_queue);
    if (!poll_queue)
        return shim;   // an in-kernel socket (RFCOMM's L2CAP link) has no poller
    struct poll_forward_table table;
    poll_forward_table_initialize(&table, &shim->forward);
    poll_wait(&shim->file, &shim->socket.wq.wait, &table.table);
    return shim;
}

/* Linux __sock_release: the protocol lets go of sk, then the socket goes. */
static void shim_socket_destroy(struct shim_socket *shim)
{
    if (shim->socket.ops) {
        shim->socket.ops->release(&shim->socket);
        shim->socket.ops = NULL;
    }
    poll_forward_detach(&shim->forward);
    kfree(shim);
}

bool __file_ref_put(file_ref_t *ref, unsigned long count)
{
    if (count == FILE_REF_NOREF) {
        long expected = (long)count;
        return atomic_long_try_cmpxchg_release(&ref->refcnt, &expected, FILE_REF_DEAD);
    }
    if (count > FILE_REF_MAXREF)
        atomic_long_set(&ref->refcnt, FILE_REF_DEAD);
    return false;
}

/* Only socket files reach fput: the shim's character files belong to their open file description alone. */
void fput(struct file *file)
{
    if (file_ref_put(&file->f_ref))
        shim_socket_destroy(container_of(file, struct shim_socket, file));
}

void linux_compatibility_socket_hold(void *socket)
{
    get_file(((struct socket *)socket)->file);
}

struct socket *sockfd_lookup(int descriptor, int *error)
{
    return linux_compatibility_socket_lookup(descriptor, error);
}

/* ── struct sock ──────────────────────────────────────────────────────────────────────────────────── */

struct sock *sk_alloc(struct net *net, int family, gfp_t priority, struct proto *protocol, int kernel)
{
    struct sock *sk = kzalloc(protocol->obj_size, priority);
    if (!sk)
        return NULL;
    sk->sk_family = family;
    sk->sk_prot = sk->sk_prot_creator = protocol;
    sk->sk_kern_sock = kernel;
    spin_lock_init(&sk->sk_lock.slock);
    init_waitqueue_head(&sk->sk_lock.wq);
    sock_net_set(sk, net);
    refcount_set(&sk->sk_wmem_alloc, 1);
    return sk;
}

static void sk_destroy(struct sock *sk)
{
    if (sk->sk_destruct)
        sk->sk_destruct(sk);
    skb_queue_purge(&sk->sk_receive_queue);
    skb_queue_purge(&sk->sk_write_queue);
    skb_queue_purge(&sk->sk_error_queue);
    kfree(sk);
}

void sk_free(struct sock *sk)
{
    if (refcount_dec_and_test(&sk->sk_wmem_alloc))
        sk_destroy(sk);
}

/* The socket's wait queue when someone sleeps on it; a sock not yet grafted onto a socket (a child before accept) has none. */
static struct socket_wq *socket_sleepers(struct sock *sk)
{
    struct socket_wq *queue = rcu_dereference_raw(sk->sk_wq);
    return skwq_has_sleeper(queue) ? queue : NULL;
}

static void sock_def_wakeup(struct sock *sk)
{
    struct socket_wq *queue = socket_sleepers(sk);
    if (queue)
        wake_up_interruptible_all(&queue->wait);
}

static void sock_def_error_report(struct sock *sk)
{
    struct socket_wq *queue = socket_sleepers(sk);
    if (queue)
        wake_up_interruptible_poll(&queue->wait, EPOLLERR);
}

void sock_def_readable(struct sock *sk)
{
    struct socket_wq *queue = socket_sleepers(sk);
    if (queue)
        wake_up_interruptible_sync_poll(&queue->wait, EPOLLIN | EPOLLPRI | EPOLLRDNORM | EPOLLRDBAND);
}

static void sock_def_write_space(struct sock *sk)
{
    struct socket_wq *queue = socket_sleepers(sk);
    if (queue && sock_writeable(sk))
        wake_up_interruptible_sync_poll(&queue->wait, EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND);
}

static void sock_def_destruct(struct sock *sk)
{
    (void)sk;
}

void sock_init_data_uid(struct socket *socket, struct sock *sk, kuid_t uid)
{
    skb_queue_head_init(&sk->sk_receive_queue);
    skb_queue_head_init(&sk->sk_write_queue);
    skb_queue_head_init(&sk->sk_error_queue);
    sk->sk_rcvbuf = SOCKET_BUFFER_MAXIMUM;
    sk->sk_sndbuf = SOCKET_BUFFER_MAXIMUM;
    sk->sk_state = TCP_CLOSE;
    sk_set_socket(sk, socket);
    sock_set_flag(sk, SOCK_ZAPPED);
    if (socket) {
        sk->sk_type = socket->type;
        RCU_INIT_POINTER(sk->sk_wq, &socket->wq);
        socket->sk = sk;
    }
    sk->sk_uid = uid;
    sk->sk_state_change = sock_def_wakeup;
    sk->sk_data_ready = sock_def_readable;
    sk->sk_write_space = sock_def_write_space;
    sk->sk_error_report = sock_def_error_report;
    sk->sk_destruct = sock_def_destruct;
    sk->sk_rcvlowat = 1;
    sk->sk_rcvtimeo = MAX_SCHEDULE_TIMEOUT;
    sk->sk_sndtimeo = MAX_SCHEDULE_TIMEOUT;
    sk->sk_stamp = SK_DEFAULT_STAMP;
    refcount_set(&sk->sk_refcnt, 1);
}

void sock_init_data(struct socket *socket, struct sock *sk)
{
    sock_init_data_uid(socket, sk, GLOBAL_ROOT_UID);
}

/* The socket lock: owned by one task at a time, the others sleep on sk_lock.wq (no backlog: nothing here queues one). */
void lock_sock_nested(struct sock *sk, int subclass)
{
    (void)subclass;
    might_sleep();
    while (sk->sk_lock.owned) {
        DEFINE_WAIT(wait);
        prepare_to_wait_exclusive(&sk->sk_lock.wq, &wait, TASK_UNINTERRUPTIBLE);
        if (sk->sk_lock.owned)
            schedule();
        finish_wait(&sk->sk_lock.wq, &wait);
    }
    sk->sk_lock.owned = 1;
}

void release_sock(struct sock *sk)
{
    sk->sk_lock.owned = 0;
    if (waitqueue_active(&sk->sk_lock.wq))
        wake_up(&sk->sk_lock.wq);
}

/* ── Buffers charged to a socket ──────────────────────────────────────────────────────────────────── */

void sock_rfree(struct sk_buff *skb)
{
    atomic_sub(skb->truesize, &skb->sk->sk_rmem_alloc);
}

void sock_wfree(struct sk_buff *skb)
{
    struct sock *sk = skb->sk;
    WARN_ON(refcount_sub_and_test(skb->truesize - 1, &sk->sk_wmem_alloc));
    sk->sk_write_space(sk);
    sk_free(sk);   // drops the last unit the skb held
}

void skb_set_owner_w(struct sk_buff *skb, struct sock *sk)
{
    skb_orphan(skb);
    skb->sk = sk;
    skb->destructor = sock_wfree;
    refcount_add(skb->truesize, &sk->sk_wmem_alloc);
}

static long send_buffer_wait(struct sock *sk, long timeout)
{
    DEFINE_WAIT(wait);
    while (sk_wmem_alloc_get(sk) >= READ_ONCE(sk->sk_sndbuf) && timeout && !sk->sk_err &&
           !(sk->sk_shutdown & SEND_SHUTDOWN) && !signal_pending(current)) {
        prepare_to_wait(sk_sleep(sk), &wait, TASK_INTERRUPTIBLE);
        if (sk_wmem_alloc_get(sk) >= READ_ONCE(sk->sk_sndbuf))
            timeout = schedule_timeout(timeout);
    }
    finish_wait(sk_sleep(sk), &wait);
    return timeout;
}

struct sk_buff *sock_alloc_send_pskb(struct sock *sk, unsigned long header_length, unsigned long data_length,
                                     int nonblocking, int *error, int maximum_page_order)
{
    (void)maximum_page_order;
    long timeout = sock_sndtimeo(sk, nonblocking);
    for (;;) {
        *error = sock_error(sk);
        if (*error)
            return NULL;
        if (sk->sk_shutdown & SEND_SHUTDOWN) {
            *error = -EPIPE;
            return NULL;
        }
        if (sk_wmem_alloc_get(sk) < READ_ONCE(sk->sk_sndbuf))
            break;
        if (!timeout) {
            *error = -EAGAIN;
            return NULL;
        }
        if (signal_pending(current)) {
            *error = sock_intr_errno(timeout);
            return NULL;
        }
        timeout = send_buffer_wait(sk, timeout);
    }
    struct sk_buff *skb = alloc_skb(header_length + data_length, sk->sk_allocation);
    if (!skb) {
        *error = -ENOBUFS;
        return NULL;
    }
    skb_set_owner_w(skb, sk);
    return skb;
}

int __sock_queue_rcv_skb(struct sock *sk, struct sk_buff *skb)
{
    if (atomic_read(&sk->sk_rmem_alloc) >= READ_ONCE(sk->sk_rcvbuf)) {
        atomic_inc(&sk->sk_drops);
        return -ENOMEM;
    }
    skb->dev = NULL;
    skb_set_owner_r(skb, sk);
    skb_dst_drop(skb);
    skb_queue_tail(&sk->sk_receive_queue, skb);
    if (!sock_flag(sk, SOCK_DEAD))
        sk->sk_data_ready(sk);
    return 0;
}

int sock_queue_rcv_skb_reason(struct sock *sk, struct sk_buff *skb, enum skb_drop_reason *reason)
{
    int error = __sock_queue_rcv_skb(sk, skb);
    if (reason)
        *reason = error ? SKB_DROP_REASON_SOCKET_RCVBUFF : SKB_NOT_DROPPED_YET;
    return error;
}

/* ── Datagrams ───────────────────────────────────────────────────────────────────────────────────── */

static int datagram_wait(struct sock *sk, int *error, long *timeout)
{
    DEFINE_WAIT(wait);
    prepare_to_wait_exclusive(sk_sleep(sk), &wait, TASK_INTERRUPTIBLE);
    int result = 0;
    if (sk->sk_err) {
        *error = sock_error(sk);
        result = 1;
    } else if (!skb_queue_empty(&sk->sk_receive_queue) || (sk->sk_shutdown & RCV_SHUTDOWN)) {
        result = 0;
    } else if (signal_pending(current)) {
        *error = sock_intr_errno(*timeout);
        result = 1;
    } else {
        *timeout = schedule_timeout(*timeout);
    }
    finish_wait(sk_sleep(sk), &wait);
    return result;
}

struct sk_buff *skb_recv_datagram(struct sock *sk, unsigned int flags, int *error)
{
    long timeout = sock_rcvtimeo(sk, flags & MSG_DONTWAIT);
    for (;;) {
        struct sk_buff *skb;
        if (flags & MSG_PEEK) {
            skb = skb_peek(&sk->sk_receive_queue);
            if (skb)
                skb_get(skb);
        } else {
            skb = skb_dequeue(&sk->sk_receive_queue);
        }
        if (skb) {
            *error = 0;
            return skb;
        }
        *error = sock_error(sk);
        if (*error)
            return NULL;
        if (sk->sk_shutdown & RCV_SHUTDOWN)
            return NULL;
        if (!timeout) {
            *error = -EAGAIN;
            return NULL;
        }
        if (datagram_wait(sk, error, &timeout))
            return NULL;
    }
}

void skb_free_datagram(struct sock *sk, struct sk_buff *skb)
{
    (void)sk;
    consume_skb(skb);
}

int skb_copy_datagram_iter(const struct sk_buff *skb, int offset, struct iov_iter *to, int length)
{
    if (offset < 0 || length < 0 || (unsigned int)(offset + length) > skb_headlen(skb))
        return -EFAULT;
    return copy_to_iter(skb->data + offset, length, to) == (size_t)length ? 0 : -EFAULT;
}

int put_cmsg(struct msghdr *message, int level, int type, int length, void *data)
{
    struct cmsghdr header = { .cmsg_level = level, .cmsg_type = type, .cmsg_len = CMSG_LEN(length) };
    if (!message->msg_control || message->msg_controllen < sizeof(header)) {
        message->msg_flags |= MSG_CTRUNC;
        return 0;
    }
    if (message->msg_controllen < header.cmsg_len) {
        message->msg_flags |= MSG_CTRUNC;
        header.cmsg_len = message->msg_controllen;
    }
    memcpy(message->msg_control, &header, sizeof(header));
    memcpy(message->msg_control + sizeof(header), data, header.cmsg_len - sizeof(header));
    size_t used = min_t(size_t, CMSG_SPACE(length), message->msg_controllen);
    message->msg_control += used;
    message->msg_controllen -= used;
    return 0;
}

void __sock_recv_cmsgs(struct msghdr *message, struct sock *sk, struct sk_buff *skb)
{
    (void)message;
    (void)sk;
    (void)skb;   // no SO_TIMESTAMP*, SO_RXQ_OVFL or SO_MARK records: setsockopt refuses them
}

/* ── SOL_SOCKET options (net/core/sock.c sk_setsockopt and sk_getsockopt, the subset these families meet) ── */

static int socket_option_set(struct sock *sk, int name, int value)
{
    switch (name) {
    case SO_RCVBUF:
        WRITE_ONCE(sk->sk_rcvbuf, clamp_t(int, value, SOCK_MIN_RCVBUF / 2, SOCKET_BUFFER_MAXIMUM) * 2);
        return 0;
    case SO_SNDBUF:
        WRITE_ONCE(sk->sk_sndbuf, clamp_t(int, value, SOCK_MIN_SNDBUF / 2, SOCKET_BUFFER_MAXIMUM) * 2);
        sk->sk_write_space(sk);
        return 0;
    case SO_PRIORITY:
        if (value > TC_PRIO_CONTROL && !capable(CAP_NET_ADMIN))
            return -EPERM;
        WRITE_ONCE(sk->sk_priority, value);
        return 0;
    case SO_KEEPALIVE:
        sock_valbool_flag(sk, SOCK_KEEPOPEN, value);
        return 0;
    case SO_REUSEADDR:
        sk->sk_reuse = value ? SK_CAN_REUSE : SK_NO_REUSE;
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

static int socket_option_get(struct sock *sk, int name, int *value)
{
    switch (name) {
    case SO_RCVBUF:     *value = READ_ONCE(sk->sk_rcvbuf); return 0;
    case SO_SNDBUF:     *value = READ_ONCE(sk->sk_sndbuf); return 0;
    case SO_PRIORITY:   *value = READ_ONCE(sk->sk_priority); return 0;
    case SO_KEEPALIVE:  *value = sock_flag(sk, SOCK_KEEPOPEN); return 0;
    case SO_REUSEADDR:  *value = sk->sk_reuse; return 0;
    case SO_ERROR:      *value = -sock_error(sk); return 0;
    case SO_ACCEPTCONN: *value = sk->sk_state == TCP_LISTEN; return 0;
    default:            return -ENOPROTOOPT;
    }
}

static int linger_set(struct sock *sk, const void *value, unsigned int length)
{
    struct linger linger;
    if (length < sizeof(linger))
        return -EINVAL;
    memcpy(&linger, value, sizeof(linger));
    sock_valbool_flag(sk, SOCK_LINGER, linger.l_onoff);
    WRITE_ONCE(sk->sk_lingertime, min_t(unsigned long, linger.l_linger, MAX_SCHEDULE_TIMEOUT / HZ) * HZ);
    return 0;
}

static int linger_get(struct sock *sk, void *value, unsigned int *length)
{
    struct linger linger = { sock_flag(sk, SOCK_LINGER), READ_ONCE(sk->sk_lingertime) / HZ };
    *length = min_t(unsigned int, *length, sizeof(linger));
    memcpy(value, &linger, *length);
    return 0;
}

/* ── Bridge entry points: every call runs as a Linux task ────────────────────────────────────────── */

#define SOCKET_CALL(expression) LINUX_COMPATIBILITY_CALL(expression, -ENOMEM)

static int socket_create(const linux_compatibility_socket_request_t *request, void *poll_queue, void **socket)
{
    const struct net_proto_family *family = families[request->domain];
    struct shim_socket *shim = shim_socket_allocate(request->type, poll_queue);
    if (!shim)
        return -ENOMEM;
    int error = family->create(&init_net, &shim->socket, request->protocol, !poll_queue);
    if (error) {
        shim->socket.ops = NULL;   // a failed create leaves nothing to release
        shim_socket_destroy(shim);
        return error;
    }
    *socket = &shim->socket;
    return 0;
}

int linux_compatibility_socket_create(const linux_compatibility_socket_request_t *request, void *poll_queue, void **socket)
{
    return SOCKET_CALL(socket_create(request, poll_queue, socket));
}

static int socket_timeouts_set(struct socket *socket, unsigned long receive_ticks, unsigned long send_ticks)
{
    struct sock *sk = socket->sk;
    if (!sk)
        return 0;
    WRITE_ONCE(sk->sk_rcvtimeo, receive_ticks ? (long)receive_ticks : MAX_SCHEDULE_TIMEOUT);
    WRITE_ONCE(sk->sk_sndtimeo, send_ticks ? (long)send_ticks : MAX_SCHEDULE_TIMEOUT);
    return 0;
}

void linux_compatibility_socket_timeouts(void *socket, unsigned long receive_ticks, unsigned long send_ticks)
{
    SOCKET_CALL(socket_timeouts_set(socket, receive_ticks, send_ticks));
}

int linux_compatibility_socket_bind(void *opened, const void *address, unsigned int length)
{
    struct socket *socket = opened;
    return SOCKET_CALL(socket->ops->bind(socket, (struct sockaddr *)address, length));
}

int linux_compatibility_socket_connect(void *opened, const void *address, unsigned int length, int file_flags)
{
    struct socket *socket = opened;
    socket->file->f_flags = file_flags;
    return SOCKET_CALL(socket->ops->connect(socket, (struct sockaddr *)address, length, file_flags));
}

int linux_compatibility_socket_listen(void *opened, int backlog)
{
    struct socket *socket = opened;
    return SOCKET_CALL(socket->ops->listen(socket, min_t(unsigned int, backlog, SOCKET_BACKLOG_MAXIMUM)));
}

static int socket_accept(struct socket *socket, int file_flags, void *poll_queue, void **accepted)
{
    struct shim_socket *shim = shim_socket_allocate(socket->type, poll_queue);
    if (!shim)
        return -ENOMEM;
    shim->socket.ops = socket->ops;
    struct proto_accept_arg argument = { .flags = file_flags };
    int error = socket->ops->accept(socket, &shim->socket, &argument);
    if (error) {
        shim->socket.ops = NULL;
        shim_socket_destroy(shim);
        return error;
    }
    *accepted = &shim->socket;
    return 0;
}

int linux_compatibility_socket_accept(void *opened, int file_flags, void *poll_queue, void **accepted)
{
    return SOCKET_CALL(socket_accept(opened, file_flags, poll_queue, accepted));
}

/* ── In-kernel sockets (RFCOMM runs over an L2CAP socket) ─────────────────────────────────────────── */

int sock_create_kern(struct net *net, int family, int type, int protocol, struct socket **result)
{
    (void)net;
    if (family < 0 || family >= NPROTO || !families[family])
        return -EAFNOSUPPORT;
    linux_compatibility_socket_request_t request = { family, type, protocol };
    return socket_create(&request, NULL, (void **)result);
}

void sock_release(struct socket *socket)
{
    fput(socket->file);
}

int kernel_bind(struct socket *socket, struct sockaddr *address, int length)
{
    return socket->ops->bind(socket, address, length);
}

int kernel_listen(struct socket *socket, int backlog)
{
    return socket->ops->listen(socket, backlog);
}

int kernel_accept(struct socket *socket, struct socket **accepted, int flags)
{
    return socket_accept(socket, flags, NULL, (void **)accepted);
}

int kernel_connect(struct socket *socket, struct sockaddr *address, int length, int flags)
{
    return socket->ops->connect(socket, address, length, flags);
}

int kernel_sendmsg(struct socket *socket, struct msghdr *message, struct kvec *vectors, size_t count, size_t length)
{
    iov_iter_kvec(&message->msg_iter, ITER_SOURCE, vectors, count, length);
    return socket->ops->sendmsg(socket, message, length);
}

static long socket_send(struct socket *socket, linux_compatibility_socket_message_t *message, int flags)
{
    struct kvec vector = { message->data, message->length };
    struct msghdr header = { .msg_name = message->address, .msg_namelen = message->address_length,
                             .msg_control = message->control, .msg_controllen = message->control_length };
    iov_iter_kvec(&header.msg_iter, ITER_SOURCE, &vector, 1, message->length);
    socket->file->f_flags = message->file_flags;
    header.msg_flags = flags | (message->file_flags & O_NONBLOCK ? MSG_DONTWAIT : 0);
    return socket->ops->sendmsg(socket, &header, message->length);
}

long linux_compatibility_socket_send(void *socket, linux_compatibility_socket_message_t *message, int flags)
{
    return SOCKET_CALL(socket_send(socket, message, flags));
}

static long socket_receive(struct socket *socket, linux_compatibility_socket_message_t *message, int flags)
{
    struct kvec vector = { message->data, message->length };
    struct msghdr header = { .msg_name = message->address, .msg_control = message->control,
                             .msg_controllen = message->control_length };
    iov_iter_kvec(&header.msg_iter, ITER_DEST, &vector, 1, message->length);
    socket->file->f_flags = message->file_flags;
    if (message->file_flags & O_NONBLOCK)
        flags |= MSG_DONTWAIT;
    long result = socket->ops->recvmsg(socket, &header, message->length, flags);
    message->address_length = header.msg_namelen;
    message->control_length -= header.msg_controllen;
    message->message_flags = header.msg_flags & (MSG_TRUNC | MSG_CTRUNC);
    return result;
}

long linux_compatibility_socket_receive(void *socket, linux_compatibility_socket_message_t *message, int flags)
{
    return SOCKET_CALL(socket_receive(socket, message, flags));
}

int linux_compatibility_socket_shutdown(void *opened, int how)
{
    struct socket *socket = opened;
    return SOCKET_CALL(socket->ops->shutdown(socket, how));
}

int linux_compatibility_socket_name(void *opened, void *address, int peer)
{
    struct socket *socket = opened;
    return SOCKET_CALL(socket->ops->getname(socket, address, peer));
}

static int socket_set_option(struct socket *socket, const linux_compatibility_socket_option_t *option)
{
    if (option->level != SOL_SOCKET)
        return socket->ops->setsockopt ? socket->ops->setsockopt(socket, option->level, option->name,
                                                                 KERNEL_SOCKPTR(option->value), option->length)
                                       : -EOPNOTSUPP;
    if (option->name == SO_LINGER)
        return linger_set(socket->sk, option->value, option->length);
    if (option->length < sizeof(int))
        return -EINVAL;
    int integer;
    memcpy(&integer, option->value, sizeof(integer));
    return socket_option_set(socket->sk, option->name, integer);
}

int linux_compatibility_socket_set_option(void *socket, const linux_compatibility_socket_option_t *option)
{
    return SOCKET_CALL(socket_set_option(socket, option));
}

/* Protocol getsockopt writes through __user pointers: value and length sit in one kernel range for the call. */
static int socket_get_option(struct socket *socket, linux_compatibility_socket_option_t *option)
{
    if (option->level == SOL_SOCKET && option->name == SO_LINGER)
        return linger_get(socket->sk, option->value, &option->length);
    if (option->level == SOL_SOCKET) {
        int integer;
        int error = socket_option_get(socket->sk, option->name, &integer);
        if (error)
            return error;
        option->length = min_t(unsigned int, option->length, sizeof(integer));
        memcpy(option->value, &integer, option->length);
        return 0;
    }
    if (!socket->ops->getsockopt)
        return -EOPNOTSUPP;
    struct { int length; u8 value[]; } *exchange = kmalloc(sizeof(int) + option->length, GFP_KERNEL);
    if (!exchange)
        return -ENOMEM;
    exchange->length = option->length;
    struct linux_compatibility_kernel_buffer range;
    linux_compatibility_kernel_buffer_enter(&range, exchange, sizeof(int) + option->length);
    int error = socket->ops->getsockopt(socket, option->level, option->name, (char __user __force *)exchange->value,
                                        (int __user __force *)&exchange->length);
    linux_compatibility_kernel_buffer_leave(&range);
    if (!error) {
        option->length = min_t(unsigned int, option->length, exchange->length);
        memcpy(option->value, exchange->value, option->length);
    }
    kfree(exchange);
    return error;
}

int linux_compatibility_socket_get_option(void *socket, linux_compatibility_socket_option_t *option)
{
    return SOCKET_CALL(socket_get_option(socket, option));
}

long linux_compatibility_socket_ioctl(void *opened, unsigned int request, unsigned long argument)
{
    struct socket *socket = opened;
    if (!socket->ops->ioctl)
        return -ENOTTY;
    return SOCKET_CALL((long)socket->ops->ioctl(socket, request, argument));
}

/* Linux sock_poll: a family without poll reports nothing. */
static unsigned int socket_poll(struct socket *socket)
{
    return socket->ops->poll ? socket->ops->poll(socket->file, socket, NULL) : 0;
}

unsigned int linux_compatibility_socket_poll(void *socket)
{
    return LINUX_COMPATIBILITY_CALL(socket_poll(socket), (unsigned int)EPOLLERR);
}

static int socket_release(struct shim_socket *shim)
{
    poll_forward_detach(&shim->forward);
    fput(&shim->file);
    return 0;
}

/* The descriptor is gone: no more poll wake-ups; the socket lives on while HIDP holds it (no task: leaked, never unlocked). */
void linux_compatibility_socket_release(void *socket)
{
    SOCKET_CALL(socket_release(shim_socket_of(socket)));
}
