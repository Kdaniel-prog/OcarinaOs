/* kernel/linux/socket.h — socket families (AF_INET, AF_NETLINK) behind the socket syscalls (see docs/linux-abi.md, "Sockets"). */
#pragma once
#include <stdint.h>
#include "task.h"

#define SOCKET_ADDRESS_MAXIMUM 128   /* sizeof(struct sockaddr_storage) */

/* One sendmsg/recvmsg call with kernel copies of the address and the iovec array; iov_base values are checked user pointers. */
typedef struct socket_message {
    const struct iovec *vectors;
    uint64_t            vector_count;
    uint8_t             address[SOCKET_ADDRESS_MAXIMUM];   /* send: destination; receive: source */
    uint32_t            address_length;                    /* send: 0 = none; receive: set by the family */
    uint64_t            control;                           /* receive: user buffer for ancillary data */
    uint64_t            control_capacity;
    uint64_t            control_length;                    /* receive: bytes of ancillary data written */
    int32_t             flags;                             /* receive: MSG_TRUNC, MSG_CTRUNC for msg_flags */
} socket_message_t;

/* NULL entries make the syscall fail with EOPNOTSUPP. Addresses and option values are kernel copies. */
typedef struct socket_family_operations {
    int64_t (*bind)(open_file_t *file, const uint8_t *address, uint32_t length);
    int64_t (*connect)(open_file_t *file, const uint8_t *address, uint32_t length);
    int64_t (*listen)(open_file_t *file, int backlog);
    int64_t (*accept)(open_file_t *file, uint32_t status_flags, open_file_t **accepted, uint8_t *address, uint32_t *address_length);
    int64_t (*send)(open_file_t *file, socket_message_t *message, int flags);
    int64_t (*receive)(open_file_t *file, socket_message_t *message, int flags);
    int64_t (*shutdown)(open_file_t *file, int how);
    int64_t (*name)(open_file_t *file, uint8_t *address, uint32_t *length, int peer);
    int64_t (*set_option)(open_file_t *file, int level, int option, const uint8_t *value, uint32_t length);
    int64_t (*get_option)(open_file_t *file, int level, int option, uint8_t *value, uint32_t *length);
} socket_family_operations_t;

/* First member of every non-Unix socket's private data. */
typedef struct socket_common {
    const socket_family_operations_t *family;
    int      domain, type, protocol;
    uint64_t receive_timeout_ticks;   /* SO_RCVTIMEO, 0 = none */
    uint64_t send_timeout_ticks;      /* SO_SNDTIMEO, 0 = none */
} socket_common_t;

/* Shared helpers (socket_syscalls.c). */
open_file_t *socket_file_create(const file_operations_t *operations, socket_common_t *socket, uint32_t status_flags);
int64_t  socket_file_read(open_file_t *file, void *buffer, uint64_t count);
int64_t  socket_file_write(open_file_t *file, const void *buffer, uint64_t count);
uint64_t socket_message_length(const socket_message_t *message);
/* Copy between kernel memory and the message's user buffers at a byte offset; return the bytes copied. */
uint64_t socket_message_gather(const socket_message_t *message, uint64_t offset, void *destination, uint64_t length);
uint64_t socket_message_scatter(socket_message_t *message, uint64_t offset, const void *source, uint64_t length);
/* Appends one control message (cmsghdr + data) to the receive buffer; sets MSG_CTRUNC when it does not fit. */
void     socket_message_put_control(socket_message_t *message, int level, int type, const void *data, uint32_t length);
/* Blocks until ready(file) is non-zero: -EAGAIN when nonblocking (or MSG_DONTWAIT) or at SO_RCVTIMEO/SO_SNDTIMEO, -ERESTARTSYS or -EINTR on a signal. */
int64_t  socket_wait(open_file_t *file, int (*ready)(open_file_t *file), int flags, int sending);
/* SIOCGIF* and SIOCSIF* on any socket (network_ioctl.c); -ENOTTY for other requests. */
int64_t  network_interface_ioctl(uint64_t request, uint64_t argument);

/* Family constructors: 0 and *file, or a negative errno. */
int inet_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file);
