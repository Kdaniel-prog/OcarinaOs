/* kernel/driver_compatibility/linux/network/algorithm/algorithm_socket.c — AF_ALG with the two algorithms BlueZ uses: "skcipher" ecb(aes) and "hash" cmac(aes) (see docs/drivers/bluetooth.md, "AF_ALG"). */
#include <linux/net.h>
#include <linux/socket.h>
#include <linux/if_alg.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <net/sock.h>
#include <crypto/aes.h>
#include <crypto/hash.h>
#include "driver_compatibility/linux/internal.h"

#define ALGORITHM_BUFFER_MAXIMUM 65536   /* bytes an operation socket gathers before it is read (af_alg's sndbuf) */

enum algorithm_kind { ALGORITHM_CIPHER, ALGORITHM_HASH };

struct algorithm {
    const char         *type;
    const char         *name;
    enum algorithm_kind kind;
};

static const struct algorithm algorithms[] = {
    { "skcipher", "ecb(aes)", ALGORITHM_CIPHER },
    { "hash", "cmac(aes)", ALGORITHM_HASH },
};

/* Every field is guarded by the socket lock (lock_sock); a child copies the parent's key when it is accepted. */
struct algorithm_sock {
    struct sock             sk;
    const struct algorithm *algorithm;
    u8                      key[AES_MAX_KEY_SIZE];
    unsigned int            key_length;            /* 0 = no ALG_SET_KEY yet */
    struct crypto_aes_ctx   cipher;                /* operation socket of ecb(aes) */
    struct crypto_shash    *hash;                  /* operation socket of cmac(aes) */
    int                     operation;             /* ALG_OP_ENCRYPT or ALG_OP_DECRYPT */
    u8                     *data;                  /* gathered input, ALGORITHM_BUFFER_MAXIMUM bytes */
    size_t                  start;                 /* first byte not yet read back */
    size_t                  length;                /* end of the gathered bytes */
};

static struct proto algorithm_proto = {
    .name = "ALG",
    .owner = THIS_MODULE,
    .obj_size = sizeof(struct algorithm_sock),
};

static const struct proto_ops listener_operations;
static const struct proto_ops operation_operations;

static struct algorithm_sock *algorithm_sock_of(struct sock *sk)
{
    return container_of(sk, struct algorithm_sock, sk);
}

static void algorithm_destruct(struct sock *sk)
{
    struct algorithm_sock *algorithm = algorithm_sock_of(sk);
    crypto_free_shash(algorithm->hash);
    kfree_sensitive(algorithm->data);
    memzero_explicit(algorithm->key, sizeof(algorithm->key));
    memzero_explicit(&algorithm->cipher, sizeof(algorithm->cipher));
}

static struct sock *algorithm_sock_create(struct net *net, struct socket *socket, int kernel)
{
    struct sock *sk = sk_alloc(net, PF_ALG, GFP_KERNEL, &algorithm_proto, kernel);
    if (!sk)
        return NULL;
    sock_init_data(socket, sk);
    sk->sk_destruct = algorithm_destruct;
    return sk;
}

static int algorithm_release(struct socket *socket)
{
    struct sock *sk = socket->sk;
    if (!sk)
        return 0;
    socket->sk = NULL;
    sock_orphan(sk);
    sock_put(sk);
    return 0;
}

/* ── The bound socket: bind, ALG_SET_KEY, accept ──────────────────────────────────────────────────── */

static const struct algorithm *algorithm_find(const struct sockaddr_alg *address)
{
    for (size_t index = 0; index < ARRAY_SIZE(algorithms); index++)
        if (!strcmp((const char *)address->salg_type, algorithms[index].type) &&
            !strcmp((const char *)address->salg_name, algorithms[index].name))
            return &algorithms[index];
    return NULL;
}

static int algorithm_bind(struct socket *socket, struct sockaddr *untyped_address, int length)
{
    struct sockaddr_alg address;
    if (length < (int)sizeof(address) || untyped_address->sa_family != AF_ALG)
        return -EINVAL;
    memcpy(&address, untyped_address, sizeof(address));
    address.salg_type[sizeof(address.salg_type) - 1] = '\0';
    address.salg_name[sizeof(address.salg_name) - 1] = '\0';
    const struct algorithm *found = algorithm_find(&address);
    if (!found)
        return -ENOENT;
    struct algorithm_sock *algorithm = algorithm_sock_of(socket->sk);
    lock_sock(&algorithm->sk);
    algorithm->algorithm = found;
    algorithm->key_length = 0;
    release_sock(&algorithm->sk);
    return 0;
}

static int algorithm_set_option(struct socket *socket, int level, int name, sockptr_t value, unsigned int length)
{
    struct algorithm_sock *algorithm = algorithm_sock_of(socket->sk);
    if (level != SOL_ALG || name != ALG_SET_KEY)
        return -ENOPROTOOPT;
    if (length != AES_KEYSIZE_128 && length != AES_KEYSIZE_192 && length != AES_KEYSIZE_256)
        return -EINVAL;
    u8 key[AES_MAX_KEY_SIZE];
    if (copy_from_sockptr(key, value, length))
        return -EFAULT;
    lock_sock(&algorithm->sk);
    int error = algorithm->algorithm ? 0 : -ENOPROTOOPT;
    if (!error) {
        memcpy(algorithm->key, key, length);
        algorithm->key_length = length;
    }
    release_sock(&algorithm->sk);
    memzero_explicit(key, sizeof(key));
    return error;
}

/* The child gets the transform its parent's algorithm and key describe. */
static int operation_prepare(struct algorithm_sock *child, const struct algorithm_sock *parent)
{
    child->algorithm = parent->algorithm;
    child->operation = ALG_OP_ENCRYPT;
    child->data = kmalloc(ALGORITHM_BUFFER_MAXIMUM, GFP_KERNEL);
    if (!child->data)
        return -ENOMEM;
    if (parent->algorithm->kind == ALGORITHM_CIPHER)
        return aes_expandkey(&child->cipher, parent->key, parent->key_length);
    child->hash = crypto_alloc_shash(parent->algorithm->name, 0, 0);
    if (IS_ERR(child->hash)) {
        int error = PTR_ERR(child->hash);
        child->hash = NULL;
        return error;
    }
    return crypto_shash_setkey(child->hash, parent->key, parent->key_length);
}

static int algorithm_accept(struct socket *socket, struct socket *accepted, struct proto_accept_arg *argument)
{
    (void)argument;
    struct algorithm_sock *parent = algorithm_sock_of(socket->sk);
    struct sock *sk = algorithm_sock_create(sock_net(&parent->sk), accepted, 0);
    if (!sk)
        return -ENOMEM;
    lock_sock(&parent->sk);
    int error = !parent->algorithm ? -EINVAL : !parent->key_length ? -ENOKEY : 0;
    if (!error)
        error = operation_prepare(algorithm_sock_of(sk), parent);
    release_sock(&parent->sk);
    if (error) {
        algorithm_release(accepted);
        return error;
    }
    accepted->ops = &operation_operations;
    accepted->state = SS_CONNECTED;
    return 0;
}

/* ── Operation sockets: data in with send, the result out with read ───────────────────────────────── */

/* ALG_SET_OP picks the direction; ecb has no IV, so ALG_SET_IV must be empty. */
static int cipher_control_parse(struct algorithm_sock *algorithm, struct msghdr *message)
{
    struct cmsghdr *control;
    for_each_cmsghdr(control, message) {
        if (!CMSG_OK(message, control))
            return -EINVAL;
        if (control->cmsg_level != SOL_ALG)
            continue;
        if (control->cmsg_type == ALG_SET_OP && control->cmsg_len == CMSG_LEN(sizeof(u32))) {
            u32 operation = *(u32 *)CMSG_DATA(control);
            if (operation != ALG_OP_ENCRYPT && operation != ALG_OP_DECRYPT)
                return -EINVAL;
            algorithm->operation = (int)operation;
        } else if (control->cmsg_type != ALG_SET_IV ||
                   control->cmsg_len < CMSG_LEN(sizeof(struct af_alg_iv)) ||
                   ((struct af_alg_iv *)CMSG_DATA(control))->ivlen) {
            return -EINVAL;
        }
    }
    return 0;
}

static int operation_send(struct socket *socket, struct msghdr *message, size_t length)
{
    struct algorithm_sock *algorithm = algorithm_sock_of(socket->sk);
    lock_sock(&algorithm->sk);
    int error = algorithm->algorithm->kind == ALGORITHM_CIPHER ? cipher_control_parse(algorithm, message) : 0;
    if (!error && algorithm->start == algorithm->length)
        algorithm->start = algorithm->length = 0;   // everything was read back: start over
    size_t room = ALGORITHM_BUFFER_MAXIMUM - algorithm->length;
    size_t copied = 0;
    if (!error && length > room)
        error = -ENOBUFS;
    if (!error) {
        copied = copy_from_iter(algorithm->data + algorithm->length, length, &message->msg_iter);
        algorithm->length += copied;
        error = copied == length ? 0 : -EFAULT;
    }
    release_sock(&algorithm->sk);
    if (!error)
        algorithm->sk.sk_data_ready(&algorithm->sk);
    return error ? error : (int)copied;
}

/* Called with the socket lock held; sk_wait_event drops it while sleeping. */
static int cipher_data_wait(struct algorithm_sock *algorithm, int flags)
{
    struct sock *sk = &algorithm->sk;
    long timeout = sock_rcvtimeo(sk, flags & MSG_DONTWAIT);
    DEFINE_WAIT_FUNC(wait, woken_wake_function);
    int error = 0;
    add_wait_queue(sk_sleep(sk), &wait);
    while (algorithm->start == algorithm->length) {
        if (!timeout) {
            error = -EAGAIN;
            break;
        }
        if (signal_pending(current)) {
            error = sock_intr_errno(timeout);
            break;
        }
        sk_wait_event(sk, &timeout, algorithm->start != algorithm->length, &wait);
    }
    remove_wait_queue(sk_sleep(sk), &wait);
    return error;
}

/* Linux needs whole blocks: the bytes read back are the gathered ones, rounded down to AES_BLOCK_SIZE. */
static int cipher_receive(struct algorithm_sock *algorithm, struct msghdr *message, size_t length, int flags)
{
    int error = cipher_data_wait(algorithm, flags);
    if (error)
        return error;
    size_t count = min(length, algorithm->length - algorithm->start);
    if (count % AES_BLOCK_SIZE)
        return -EINVAL;
    u8 *data = algorithm->data + algorithm->start;
    for (size_t offset = 0; offset < count; offset += AES_BLOCK_SIZE) {
        if (algorithm->operation == ALG_OP_ENCRYPT)
            aes_encrypt(&algorithm->cipher, data + offset, data + offset);
        else
            aes_decrypt(&algorithm->cipher, data + offset, data + offset);
    }
    algorithm->start += count;
    return copy_to_iter(data, count, &message->msg_iter) == count ? (int)count : -EFAULT;
}

/* The digest of everything sent since the last read; a shorter buffer gets the start and MSG_TRUNC. */
static int hash_receive(struct algorithm_sock *algorithm, struct msghdr *message, size_t length)
{
    u8 digest[AES_BLOCK_SIZE];
    int error = crypto_shash_tfm_digest(algorithm->hash, algorithm->data + algorithm->start,
                                        algorithm->length - algorithm->start, digest);
    algorithm->start = algorithm->length = 0;
    if (error)
        return error;
    size_t count = min(length, sizeof(digest));
    if (count < sizeof(digest))
        message->msg_flags |= MSG_TRUNC;
    error = copy_to_iter(digest, count, &message->msg_iter) == count ? (int)count : -EFAULT;
    memzero_explicit(digest, sizeof(digest));
    return error;
}

static int operation_receive(struct socket *socket, struct msghdr *message, size_t length, int flags)
{
    struct algorithm_sock *algorithm = algorithm_sock_of(socket->sk);
    lock_sock(&algorithm->sk);
    int result = algorithm->algorithm->kind == ALGORITHM_CIPHER ? cipher_receive(algorithm, message, length, flags)
                                                                  : hash_receive(algorithm, message, length);
    release_sock(&algorithm->sk);
    return result;
}

/* af_alg_poll: readable with gathered data (a hash always has a digest to give), writable with room. */
static __poll_t operation_poll(struct file *file, struct socket *socket, struct poll_table_struct *wait)
{
    struct algorithm_sock *algorithm = algorithm_sock_of(socket->sk);
    sock_poll_wait(file, socket, wait);
    __poll_t mask = 0;
    if (algorithm->algorithm->kind == ALGORITHM_HASH || READ_ONCE(algorithm->length) != READ_ONCE(algorithm->start))
        mask |= EPOLLIN | EPOLLRDNORM;
    if (READ_ONCE(algorithm->length) < ALGORITHM_BUFFER_MAXIMUM)
        mask |= EPOLLOUT | EPOLLWRNORM;
    return mask;
}

static const struct proto_ops listener_operations = {
    .family = PF_ALG, .owner = THIS_MODULE, .release = algorithm_release, .bind = algorithm_bind,
    .connect = sock_no_connect, .socketpair = sock_no_socketpair, .accept = algorithm_accept,
    .getname = sock_no_getname, .listen = sock_no_listen, .shutdown = sock_no_shutdown,
    .setsockopt = algorithm_set_option, .sendmsg = sock_no_sendmsg, .recvmsg = sock_no_recvmsg, .mmap = sock_no_mmap,
};

static const struct proto_ops operation_operations = {
    .family = PF_ALG, .owner = THIS_MODULE, .release = algorithm_release, .bind = sock_no_bind,
    .connect = sock_no_connect, .socketpair = sock_no_socketpair, .accept = sock_no_accept,
    .getname = sock_no_getname, .poll = operation_poll, .listen = sock_no_listen, .shutdown = sock_no_shutdown,
    .sendmsg = operation_send, .recvmsg = operation_receive, .mmap = sock_no_mmap,
};

static int algorithm_create(struct net *net, struct socket *socket, int protocol, int kernel)
{
    if (socket->type != SOCK_SEQPACKET)
        return -ESOCKTNOSUPPORT;
    if (protocol)
        return -EPROTONOSUPPORT;
    if (!algorithm_sock_create(net, socket, kernel))
        return -ENOMEM;
    socket->ops = &listener_operations;
    return 0;
}

static const struct net_proto_family algorithm_family = {
    .family = PF_ALG,
    .create = algorithm_create,
    .owner = THIS_MODULE,
};

static int __init algorithm_socket_initialize(void)
{
    return sock_register(&algorithm_family);
}
module_init(algorithm_socket_initialize);
