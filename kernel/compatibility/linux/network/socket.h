/* kernel/compatibility/linux/network/socket.h — socket families (AF_INET, AF_INET6, AF_NETLINK, AF_PACKET) behind the socket syscalls (see docs/kernel/linux-abi.md, "Sockets"). */
#pragma once
#include <stdint.h>
#include "compatibility/linux/process/task.h"

#define SOCKET_ADDRESS_MAXIMUM 128   /* sizeof(struct sockaddr_storage) */
#define SOCKET_OPTION_MAXIMUM  320   /* longest option value the families take (struct tcp_info) */
#define TRANSMIT_QUEUE_LENGTH  1000  /* Linux default txqueuelen, reported for every interface */

/* A socket address in kernel memory and its length in bytes. */
typedef struct socket_address {
    union {
        uint16_t           family;
        struct sockaddr_in inet;
        struct sockaddr_in6 inet6;
        struct sockaddr_un local;
        uint8_t            bytes[SOCKET_ADDRESS_MAXIMUM];
    };
    uint32_t length;
} socket_address_t;

/* One send or receive; the iovecs point to checked user memory unless kernel_buffers is set (read and write bounce). */
typedef struct socket_message {
    const struct iovec *vectors;
    uint64_t            vector_count;
    int                 kernel_buffers;
    socket_address_t    address;            /* send: destination, length 0 = none; receive: source, set by the family */
    uint64_t            control;            /* receive: user buffer for ancillary data */
    uint64_t            control_capacity;
    uint64_t            control_length;     /* receive: bytes of ancillary data written */
    int32_t             flags;              /* receive: MSG_TRUNC, MSG_CTRUNC for msg_flags */
    const uint8_t      *send_control;       /* send: kernel copy of the ancillary data, NULL = none */
    uint64_t            send_control_length;
} socket_message_t;

/* One setsockopt or getsockopt call with a kernel copy of the value; get_option shrinks length to the bytes written. */
typedef struct socket_option {
    int      level;
    int      name;
    uint32_t length;
    uint8_t  value[SOCKET_OPTION_MAXIMUM];
} socket_option_t;

/* NULL entries make the syscall fail with EOPNOTSUPP. */
typedef struct socket_family_operations {
    int64_t (*bind)(open_file_t *file, const socket_address_t *address);
    int64_t (*connect)(open_file_t *file, const socket_address_t *address);
    int64_t (*listen)(open_file_t *file, int backlog);
    int64_t (*accept)(open_file_t *file, uint32_t status_flags, open_file_t **accepted, socket_address_t *peer);
    int64_t (*send)(open_file_t *file, socket_message_t *message, int flags);
    int64_t (*receive)(open_file_t *file, socket_message_t *message, int flags);
    int64_t (*shutdown)(open_file_t *file, int how);
    int64_t (*name)(open_file_t *file, socket_address_t *address, int peer);
    int64_t (*set_option)(open_file_t *file, const socket_option_t *option);
    int64_t (*get_option)(open_file_t *file, socket_option_t *option);
    int      network_stack;   /* the state lives in kernel/net: every call runs under the network lock */
} socket_family_operations_t;

/* First member of every non-Unix socket's private data. */
typedef struct socket_common {
    const socket_family_operations_t *family;
    int      domain, type, protocol;
    uint64_t receive_timeout_ticks;   /* SO_RCVTIMEO, 0 = none */
    uint64_t send_timeout_ticks;      /* SO_SNDTIMEO, 0 = none */
    linux_wait_queue_t queue;         /* woken by the network stack when readiness changes */
} socket_common_t;

/* Calls into a socket's family (socket_family.c); a missing operation fails with EOPNOTSUPP, or ENOPROTOOPT for options. */
int64_t socket_family_bind(open_file_t *file, const socket_address_t *address);
int64_t socket_family_connect(open_file_t *file, const socket_address_t *address);
int64_t socket_family_listen(open_file_t *file, int backlog);
int64_t socket_family_accept(open_file_t *file, uint32_t status_flags, open_file_t **accepted, socket_address_t *peer);
int64_t socket_family_send(open_file_t *file, socket_message_t *message, int flags);
int64_t socket_family_receive(open_file_t *file, socket_message_t *message, int flags);
int64_t socket_family_shutdown(open_file_t *file, int how);
int64_t socket_family_name(open_file_t *file, socket_address_t *address, int peer);
int64_t socket_family_set_option(open_file_t *file, const socket_option_t *option);
int64_t socket_family_get_option(open_file_t *file, socket_option_t *option);

/* Shared helpers (socket_syscalls.c). */
open_file_t *socket_file_create(const file_operations_t *operations, socket_common_t *socket, uint32_t status_flags);
int64_t  socket_file_read(open_file_t *file, void *buffer, uint64_t count);
int64_t  socket_file_write(open_file_t *file, const void *buffer, uint64_t count);
uint64_t socket_message_length(const socket_message_t *message);
/* Copy between kernel memory and the message's buffers at a byte offset; return the bytes copied (fewer on a fault). */
uint64_t socket_message_gather(const socket_message_t *message, uint64_t offset, void *destination, uint64_t length);
uint64_t socket_message_scatter(socket_message_t *message, uint64_t offset, const void *source, uint64_t length);
/* Appends one control message (a cmsghdr followed by cmsg_len - sizeof(cmsghdr) data bytes); MSG_CTRUNC when it does not fit. */
void     socket_message_put_control(socket_message_t *message, const struct cmsghdr *control);
/* Reads an int option value (Linux accepts any length >= 4, and a single byte for some IP options) or writes one back. */
int64_t  socket_option_integer(const socket_option_t *option, int *result);
int64_t  socket_option_put_integer(socket_option_t *option, int integer);
/* Blocks until ready(file) is non-zero: -EAGAIN when nonblocking (or MSG_DONTWAIT) or at SO_RCVTIMEO/SO_SNDTIMEO, -ERESTARTSYS or -EINTR on a signal. */
int64_t  socket_wait(open_file_t *file, int (*ready)(open_file_t *file), int flags, int sending);
/* SIGPIPE to the calling thread for a send on a broken connection. */
void     socket_broken_pipe(void);
/* SIOCGIF* and SIOCSIF* on any socket (network_ioctl.c); -ENOTTY for other requests. */
int64_t  network_interface_ioctl(uint64_t request, uint64_t argument);

/* Family constructors: 0 and *file, or a negative errno. */
/* What socket(2) asked for. */
typedef struct { int domain, type, protocol; uint32_t status_flags; } socket_request_t;
int inet_socket_create(const socket_request_t *request, open_file_t **file);
int netlink_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file);

/* socket_syscalls.c: the socket calls on an open file, for io_uring (fixed files have no descriptor); -ENOTSOCK otherwise. */
typedef struct socket_accept {
    uint64_t user_address;          /* peer address, 0 = not wanted */
    uint64_t user_length_address;
    uint64_t flags;                 /* SOCK_NONBLOCK (SOCK_CLOEXEC is for the descriptor) */
} socket_accept_t;
typedef struct socket_transfer {
    open_file_t *file;
    uint64_t     buffer;            /* user buffer */
    uint64_t     length;
    uint64_t     flags;             /* MSG_* */
} socket_transfer_t;
int64_t socket_connect(open_file_t *file, uint64_t user_address, uint64_t length);
/* *accepted gets the new connection, not yet installed in a descriptor table. */
int64_t socket_accept(open_file_t *file, const socket_accept_t *request, open_file_t **accepted);
int64_t socket_send(const socket_transfer_t *transfer);
int64_t socket_receive(const socket_transfer_t *transfer);
int packet_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file);
/* Kernel uevent (kernel/device/uevent.c) to every NETLINK_KOBJECT_UEVENT socket in group 1. */
void netlink_kobject_uevent_broadcast(const void *message, uint32_t length);
