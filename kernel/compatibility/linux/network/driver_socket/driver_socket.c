/* kernel/compatibility/linux/network/driver_socket/driver_socket.c — sockets of families implemented by Linux code in the driver shim (AF_BLUETOOTH): each call is forwarded with kernel copies of its buffers (see docs/drivers/bluetooth.md). */
#include "driver_socket.h"
#include "compatibility/linux/network/socket.h"
#include "compatibility/linux/file/fd.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include "driver_compatibility/linux/device_bridge.h"

#define DRIVER_SOCKET_TRANSFER_MAXIMUM 65536   /* larger than any L2CAP, SCO, ISO or HCI frame */
#define DRIVER_SOCKET_CONTROL_MAXIMUM  256

/* Implemented by the shim; absent from the default kernel, which then has no such family. */
#pragma weak linux_compatibility_socket_family_present
#pragma weak linux_compatibility_socket_create
#pragma weak linux_compatibility_socket_timeouts
#pragma weak linux_compatibility_socket_bind
#pragma weak linux_compatibility_socket_connect
#pragma weak linux_compatibility_socket_listen
#pragma weak linux_compatibility_socket_accept
#pragma weak linux_compatibility_socket_send
#pragma weak linux_compatibility_socket_receive
#pragma weak linux_compatibility_socket_shutdown
#pragma weak linux_compatibility_socket_name
#pragma weak linux_compatibility_socket_set_option
#pragma weak linux_compatibility_socket_get_option
#pragma weak linux_compatibility_socket_ioctl
#pragma weak linux_compatibility_socket_poll
#pragma weak linux_compatibility_socket_release
#pragma weak linux_compatibility_socket_hold

typedef struct driver_socket {
    socket_common_t common;
    void           *linux_socket;
} driver_socket_t;

static const file_operations_t driver_socket_operations;

static void *linux_socket_of(open_file_t *file) { return ((driver_socket_t *)file->private_data)->linux_socket; }

static int file_flags(open_file_t *file) { return (int)(file->status_flags & O_NONBLOCK); }

static void timeouts_hand_over(open_file_t *file) {
    driver_socket_t *socket = file->private_data;
    linux_compatibility_socket_timeouts(socket->linux_socket, socket->common.receive_timeout_ticks, socket->common.send_timeout_ticks);
}

static driver_socket_t *driver_socket_allocate(int domain, int type, int protocol) {
    driver_socket_t *socket = kmalloc(sizeof(driver_socket_t));
    if (!socket) return NULL;
    memory_set(socket, 0, sizeof(driver_socket_t));
    socket->common.domain = domain;
    socket->common.type = type;
    socket->common.protocol = protocol;
    return socket;
}

static int64_t driver_bind(open_file_t *file, const socket_address_t *address) {
    return linux_compatibility_socket_bind(linux_socket_of(file), address->bytes, address->length);
}

static int64_t driver_connect(open_file_t *file, const socket_address_t *address) {
    timeouts_hand_over(file);
    return linux_compatibility_socket_connect(linux_socket_of(file), address->bytes, address->length, file_flags(file));
}

static int64_t driver_listen(open_file_t *file, int backlog) {
    return linux_compatibility_socket_listen(linux_socket_of(file), backlog);
}

static int64_t driver_accept(open_file_t *file, uint32_t status_flags, open_file_t **accepted, socket_address_t *peer) {
    driver_socket_t *listener = file->private_data;
    driver_socket_t *socket = driver_socket_allocate(listener->common.domain, listener->common.type, listener->common.protocol);
    if (!socket) return -ENOMEM;
    socket->common.family = listener->common.family;
    timeouts_hand_over(file);
    int result = linux_compatibility_socket_accept(listener->linux_socket, file_flags(file), &socket->common.queue,
                                                   &socket->linux_socket);
    if (result < 0) { kfree(socket); return result; }
    *accepted = socket_file_create(&driver_socket_operations, &socket->common, status_flags);
    if (!*accepted) {
        linux_compatibility_socket_release(socket->linux_socket);
        kfree(socket);
        return -ENOMEM;
    }
    int length = linux_compatibility_socket_name(socket->linux_socket, peer->bytes, 1);
    peer->length = length > 0 ? (uint32_t)length : 0;
    return 0;
}

static int64_t driver_send(open_file_t *file, socket_message_t *message, int flags) {
    driver_socket_t *socket = file->private_data;
    uint64_t length = socket_message_length(message);
    if (length > DRIVER_SOCKET_TRANSFER_MAXIMUM) {
        if (socket->common.type != SOCK_STREAM) return -EMSGSIZE;
        length = DRIVER_SOCKET_TRANSFER_MAXIMUM;   // a stream send may return a partial count
    }
    uint8_t *data = kmalloc(length ? length : 1);
    if (!data) return -ENOBUFS;
    int64_t result = -EFAULT;
    if (socket_message_gather(message, 0, data, length) == length) {
        linux_compatibility_socket_message_t transfer = {
            .data = data, .length = length, .address = message->address.length ? message->address.bytes : NULL,
            .address_length = message->address.length, .control = (void *)message->send_control,
            .control_length = message->send_control_length, .file_flags = file_flags(file),
        };
        timeouts_hand_over(file);
        result = linux_compatibility_socket_send(socket->linux_socket, &transfer, flags);
    }
    kfree(data);
    return result;
}

/* Hands each cmsghdr record the shim wrote to the caller's control buffer. */
static void control_deliver(socket_message_t *message, const uint8_t *control, uint64_t length) {
    uint64_t offset = 0;
    while (offset + sizeof(struct cmsghdr) <= length) {
        const struct cmsghdr *header = (const struct cmsghdr *)(control + offset);
        if (header->cmsg_len < sizeof(struct cmsghdr) || offset + header->cmsg_len > length) break;
        socket_message_put_control(message, header);
        offset += CMSG_ALIGN(header->cmsg_len);
    }
}

static int64_t driver_receive(open_file_t *file, socket_message_t *message, int flags) {
    driver_socket_t *socket = file->private_data;
    uint64_t length = socket_message_length(message);
    if (length > DRIVER_SOCKET_TRANSFER_MAXIMUM) length = DRIVER_SOCKET_TRANSFER_MAXIMUM;
    uint8_t *data = kmalloc(length + DRIVER_SOCKET_CONTROL_MAXIMUM);
    if (!data) return -ENOBUFS;
    linux_compatibility_socket_message_t transfer = {
        .data = data, .length = length, .address = message->address.bytes,
        .control = data + length, .control_length = message->control ? DRIVER_SOCKET_CONTROL_MAXIMUM : 0,
        .file_flags = file_flags(file),
    };
    timeouts_hand_over(file);
    int64_t result = linux_compatibility_socket_receive(socket->linux_socket, &transfer, flags);
    if (result >= 0) {
        uint64_t copied = (uint64_t)result < length ? (uint64_t)result : length;
        if (socket_message_scatter(message, 0, data, copied) < copied) result = -EFAULT;
        message->address.length = transfer.address_length;
        message->flags |= transfer.message_flags;
        control_deliver(message, transfer.control, transfer.control_length);
    }
    kfree(data);
    return result;
}

static int64_t driver_shutdown(open_file_t *file, int how) {
    return linux_compatibility_socket_shutdown(linux_socket_of(file), how);
}

static int64_t driver_name(open_file_t *file, socket_address_t *address, int peer) {
    int length = linux_compatibility_socket_name(linux_socket_of(file), address->bytes, peer);
    if (length < 0) return length;
    address->length = (uint32_t)length;
    return 0;
}

static int64_t driver_set_option(open_file_t *file, const socket_option_t *option) {
    linux_compatibility_socket_option_t transfer = { option->level, option->name, (void *)option->value, option->length };
    return linux_compatibility_socket_set_option(linux_socket_of(file), &transfer);
}

static int64_t driver_get_option(open_file_t *file, socket_option_t *option) {
    linux_compatibility_socket_option_t transfer = { option->level, option->name, option->value, option->length };
    int result = linux_compatibility_socket_get_option(linux_socket_of(file), &transfer);
    option->length = transfer.length;
    return result;
}

static int driver_poll(open_file_t *file, poll_table_t *table) {
    driver_socket_t *socket = file->private_data;
    poll_wait(table, &socket->common.queue);
    return (int)linux_compatibility_socket_poll(socket->linux_socket);
}

static int64_t driver_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    return linux_compatibility_socket_ioctl(linux_socket_of(file), (unsigned int)request, argument);
}

static void driver_release(open_file_t *file) {
    driver_socket_t *socket = file->private_data;
    linux_compatibility_socket_release(socket->linux_socket);
    linux_wait_queue_destroy(&socket->common.queue);
    kfree(socket);
}

static const socket_family_operations_t driver_family = {
    .bind = driver_bind, .connect = driver_connect, .listen = driver_listen, .accept = driver_accept, .send = driver_send,
    .receive = driver_receive, .shutdown = driver_shutdown, .name = driver_name,
    .set_option = driver_set_option, .get_option = driver_get_option,
};

static const file_operations_t driver_socket_operations = {
    .read = socket_file_read, .write = socket_file_write, .poll = driver_poll, .ioctl = driver_ioctl, .release = driver_release,
    .lock_free = 1,   // the Linux lock guards the Linux side (docs/drivers/bluetooth.md, "Locking")
};

int driver_socket_family_present(int domain) {
    return linux_compatibility_socket_family_present && linux_compatibility_socket_family_present(domain);
}

int driver_socket_create(const socket_request_t *request, open_file_t **file) {
    driver_socket_t *socket = driver_socket_allocate(request->domain, request->type, request->protocol);
    if (!socket) return -ENOMEM;
    socket->common.family = &driver_family;
    linux_compatibility_socket_request_t linux_request = { request->domain, request->type, request->protocol };
    int result = linux_compatibility_socket_create(&linux_request, &socket->common.queue, &socket->linux_socket);
    if (result < 0) { kfree(socket); return result; }
    *file = socket_file_create(&driver_socket_operations, &socket->common, request->status_flags);
    if (!*file) {
        linux_compatibility_socket_release(socket->linux_socket);
        kfree(socket);
        return -ENOMEM;
    }
    return 0;
}

/* sockfd_lookup for HIDP: the shim's own reference keeps the socket once the file reference is dropped again. */
void *linux_compatibility_socket_lookup(int descriptor, int *error) {
    open_file_t *file = fd_get_current_reference(descriptor);
    if (!file) { *error = -EBADF; return NULL; }
    void *socket = file->operations == &driver_socket_operations ? linux_socket_of(file) : NULL;
    if (socket) linux_compatibility_socket_hold(socket);
    else *error = -ENOTSOCK;
    open_file_release(file);
    return socket;
}
