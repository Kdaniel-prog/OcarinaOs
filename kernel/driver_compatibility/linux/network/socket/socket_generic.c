/* kernel/driver_compatibility/linux/network/socket/socket_generic.c — the generic socket helpers protocol families call: sock_no_*, datagram_poll, credentials and time stamps (see docs/drivers/bluetooth.md, "Sockets"). */
#include <linux/net.h>
#include <linux/if.h>
#include <linux/netdevice.h>
#include <linux/filter.h>
#include <linux/time32.h>
#include <linux/uaccess.h>
#include <net/sock.h>
#include <net/scm.h>
#include "driver_compatibility/linux/internal.h"

/* ── Operations a family leaves out ───────────────────────────────────────────────────────────────── */

int sock_no_bind(struct socket *socket, struct sockaddr *address, int length)
{
    (void)socket, (void)address, (void)length;
    return -EOPNOTSUPP;
}

int sock_no_connect(struct socket *socket, struct sockaddr *address, int length, int flags)
{
    (void)socket, (void)address, (void)length, (void)flags;
    return -EOPNOTSUPP;
}

int sock_no_socketpair(struct socket *first, struct socket *second)
{
    (void)first, (void)second;
    return -EOPNOTSUPP;
}

int sock_no_accept(struct socket *socket, struct socket *accepted, struct proto_accept_arg *argument)
{
    (void)socket, (void)accepted, (void)argument;
    return -EOPNOTSUPP;
}

int sock_no_getname(struct socket *socket, struct sockaddr *address, int peer)
{
    (void)socket, (void)address, (void)peer;
    return -EOPNOTSUPP;
}

int sock_no_listen(struct socket *socket, int backlog)
{
    (void)socket, (void)backlog;
    return -EOPNOTSUPP;
}

int sock_no_shutdown(struct socket *socket, int how)
{
    (void)socket, (void)how;
    return -EOPNOTSUPP;
}

int sock_no_sendmsg(struct socket *socket, struct msghdr *message, size_t length)
{
    (void)socket, (void)message, (void)length;
    return -EOPNOTSUPP;
}

int sock_no_recvmsg(struct socket *socket, struct msghdr *message, size_t length, int flags)
{
    (void)socket, (void)message, (void)length, (void)flags;
    return -EOPNOTSUPP;
}

int sock_no_mmap(struct file *file, struct socket *socket, struct vm_area_struct *area)
{
    (void)file, (void)socket, (void)area;
    return -ENODEV;
}

/* ── Polling ──────────────────────────────────────────────────────────────────────────────────────── */

static bool connection_based(const struct sock *sk)
{
    return sk->sk_type == SOCK_SEQPACKET || sk->sk_type == SOCK_STREAM;
}

__poll_t datagram_poll(struct file *file, struct socket *socket, poll_table *wait)
{
    struct sock *sk = socket->sk;
    sock_poll_wait(file, socket, wait);
    __poll_t mask = 0;
    if (READ_ONCE(sk->sk_err) || !skb_queue_empty_lockless(&sk->sk_error_queue))
        mask |= EPOLLERR;
    u8 shutdown = READ_ONCE(sk->sk_shutdown);
    if (shutdown & RCV_SHUTDOWN)
        mask |= EPOLLRDHUP | EPOLLIN | EPOLLRDNORM;
    if (shutdown == SHUTDOWN_MASK)
        mask |= EPOLLHUP;
    if (!skb_queue_empty_lockless(&sk->sk_receive_queue))
        mask |= EPOLLIN | EPOLLRDNORM;
    if (connection_based(sk)) {
        int state = READ_ONCE(sk->sk_state);
        if (state == TCP_CLOSE)
            mask |= EPOLLHUP;
        if (state == TCP_SYN_SENT)
            return mask;
    }
    if (sock_writeable(sk))
        mask |= EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
    else
        sk_set_bit(SOCKWQ_ASYNC_NOSPACE, sk);
    return mask;
}

/* ── Credentials, control messages and filters ───────────────────────────────────────────────────── */

bool sk_capable(const struct sock *sk, int capability)
{
    (void)sk;
    return capable(capability);
}

/* No family here takes SO_ATTACH_FILTER, so every packet passes. */
int sk_filter_trim_cap(struct sock *sk, struct sk_buff *skb, unsigned int cap, enum skb_drop_reason *reason)
{
    (void)sk, (void)skb, (void)cap, (void)reason;
    return 0;
}

void scm_recv(struct socket *socket, struct msghdr *message, struct scm_cookie *cookie, int flags)
{
    (void)flags;
    struct sock *sk = socket->sk;
    if (sk->sk_scm_credentials && !message->msg_control)
        message->msg_flags |= MSG_CTRUNC;
    if (sk->sk_scm_credentials && message->msg_control) {
        struct ucred credentials = { .pid = cookie->creds.pid, .uid = __kuid_val(cookie->creds.uid),
                                     .gid = __kgid_val(cookie->creds.gid) };
        put_cmsg(message, SOL_SOCKET, SCM_CREDENTIALS, sizeof(credentials), &credentials);
    }
    put_pid(cookie->pid);
}

/* Linux __sock_cmsg_send for the records these families take: SO_PRIORITY and SO_TIMESTAMPING; other levels are the protocol's. */
static int socket_control_record(struct sock *sk, const struct cmsghdr *control, struct sockcm_cookie *cookie)
{
    if (control->cmsg_len != CMSG_LEN(sizeof(u32)))
        return -EINVAL;
    u32 value = *(const u32 *)CMSG_DATA(control);
    switch (control->cmsg_type) {
    case SO_PRIORITY:
        if (value > TC_PRIO_CONTROL && !sk_capable(sk, CAP_NET_ADMIN))
            return -EPERM;
        cookie->priority = value;
        return 0;
    case SO_TIMESTAMPING_OLD:
        if (value & ~SOF_TIMESTAMPING_TX_RECORD_MASK)
            return -EINVAL;
        cookie->tsflags = (cookie->tsflags & ~SOF_TIMESTAMPING_TX_RECORD_MASK) | value;
        return 0;
    default:
        return -EINVAL;
    }
}

int sock_cmsg_send(struct sock *sk, struct msghdr *message, struct sockcm_cookie *cookie)
{
    struct cmsghdr *control;
    for_each_cmsghdr(control, message) {
        if (!CMSG_OK(message, control))
            return -EINVAL;
        if (control->cmsg_level != SOL_SOCKET)
            continue;
        int error = socket_control_record(sk, control, cookie);
        if (error)
            return error;
    }
    return 0;
}

int get_user_ifreq(struct ifreq *request, void __user **data, void __user *argument)
{
    if (copy_from_user(request, argument, sizeof(*request)))
        return -EFAULT;
    if (data)
        *data = request->ifr_data;
    request->ifr_name[IFNAMSIZ - 1] = '\0';
    return 0;
}

int put_user_ifreq(struct ifreq *request, void __user *argument)
{
    return copy_to_user(argument, request, sizeof(*request)) ? -EFAULT : 0;
}

/* ── Time stamps: SO_TIMESTAMP on receive and SIOCGSTAMP; SO_TIMESTAMPING is not offered ──────────── */

void __sock_recv_timestamp(struct msghdr *message, struct sock *sk, struct sk_buff *skb)
{
    if (!sock_flag(sk, SOCK_RCVTSTAMP))
        return;
    struct __kernel_old_timeval time = ns_to_kernel_old_timeval(skb->tstamp ? skb->tstamp : ktime_get_real());
    put_cmsg(message, SOL_SOCKET, SO_TIMESTAMP_OLD, sizeof(time), &time);
}

void __sock_recv_wifi_status(struct msghdr *message, struct sock *sk, struct sk_buff *skb)
{
    (void)message, (void)sk, (void)skb;   // SO_WIFI_STATUS is never set on these families
}

void __sock_tx_timestamp(__u32 timestamp_flags, __u8 *transmit_flags)
{
    if (timestamp_flags & SOF_TIMESTAMPING_TX_SOFTWARE)
        *transmit_flags |= SKBTX_SW_TSTAMP;
    if (timestamp_flags & SOF_TIMESTAMPING_TX_SCHED)
        *transmit_flags |= SKBTX_SCHED_TSTAMP;
}

/* Without SO_TIMESTAMPING nobody reads the error queue, so the completion report is dropped. */
void __skb_tstamp_tx(struct sk_buff *original, const struct sk_buff *acknowledgement,
                     struct skb_shared_hwtstamps *hardware_stamps, struct sock *sk, int type)
{
    (void)original, (void)acknowledgement, (void)hardware_stamps, (void)sk, (void)type;
}

int sock_recv_errqueue(struct sock *sk, struct msghdr *message, int length, int level, int type)
{
    (void)sk, (void)message, (void)length, (void)level, (void)type;
    return -EAGAIN;
}

int sock_gettstamp(struct socket *socket, void __user *user_stamp, bool timeval, bool time32)
{
    (void)time32;   // there is no 32-bit compat syscall layer
    ktime_t stamp = sock_read_timestamp(socket->sk);
    if (!stamp) {
        stamp = ktime_get_real();
        sock_write_timestamp(socket->sk, stamp);
    }
    struct timespec64 time = ktime_to_timespec64(stamp);
    struct { s64 seconds; s64 fraction; } value = { time.tv_sec, timeval ? time.tv_nsec / NSEC_PER_USEC : time.tv_nsec };
    return copy_to_user(user_stamp, &value, sizeof(value)) ? -EFAULT : 0;
}
