/* kernel/compatibility/linux/network/packet/packet_socket.c — AF_PACKET sockets (SOCK_RAW and SOCK_DGRAM) on Ethernet interfaces, used by DHCP servers and hostapd/wpa_supplicant (see docs/kernel/linux-abi.md, "Sockets"). */
#include "compatibility/linux/network/inet/inet_socket.h"
#include "net/core/network_interface.h"
#include "net/core/network_lock.h"
#include "mm/heap/heap.h"
#include <stddef.h>

/* Linux values (linux/if_packet.h, linux/if_ether.h). */
#define ETH_P_ALL          0x0003
#define PACKET_HOST        0
#define PACKET_BROADCAST   1
#define PACKET_MULTICAST   2
#define PACKET_OTHERHOST   3
#define PACKET_BUFFER_DEFAULT 212992   /* net.core.rmem_default */

struct sockaddr_ll {
    uint16_t sll_family;
    uint16_t sll_protocol;      /* network byte order */
    int32_t  sll_ifindex;
    uint16_t sll_hatype;
    uint8_t  sll_pkttype;
    uint8_t  sll_halen;
    uint8_t  sll_addr[8];
};

typedef struct packet_socket {
    socket_common_t        common;
    struct packet_socket  *next;              /* every packet socket, for the frame tap */
    uint16_t               protocol;          /* network byte order; 0 receives nothing */
    int                    interface_index;   /* bind; 0 = every interface */
    inet_options_t         socket_options;
    network_packet_queue_t receive_queue;     /* whole frames; SOCK_DGRAM skips the Ethernet header on read */
} packet_socket_t;

/* Linear list under the network lock: a system has a handful of packet sockets (Linux keeps a list per protocol, too). */
static packet_socket_t *packet_sockets;

static uint8_t packet_type(const network_interface_t *interface, const ethernet_header_t *header) {
    static const uint8_t broadcast[MAC_ADDRESS_LENGTH] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    if (!memory_compare(header->destination, broadcast, MAC_ADDRESS_LENGTH)) return PACKET_BROADCAST;
    if (header->destination[0] & 1) return PACKET_MULTICAST;
    return memory_compare(header->destination, interface->mac_address, MAC_ADDRESS_LENGTH) ? PACKET_OTHERHOST : PACKET_HOST;
}

static int frame_matches(const packet_socket_t *socket, const network_interface_t *interface, uint16_t type) {
    if (!socket->protocol || (socket->interface_index && socket->interface_index != interface->index)) return 0;
    return socket->protocol == htons(ETH_P_ALL) || socket->protocol == type;
}

/* Every received Ethernet frame passes here, under the network lock, before the protocols see it. */
static void frame_received(network_interface_t *interface, const uint8_t *frame, uint32_t length) {
    const ethernet_header_t *header = (const ethernet_header_t *)frame;
    for (packet_socket_t *socket = packet_sockets; socket; socket = socket->next) {
        if (!frame_matches(socket, interface, header->type)) continue;
        if (socket->receive_queue.bytes + length > socket->socket_options.receive_buffer) continue;   // full: dropped, as on Linux
        network_packet_t *packet = network_packet_allocate(0, length);
        if (!packet) continue;
        memory_copy(packet->data, frame, length);
        packet->interface_index = interface->index;
        packet->destination_port = packet_type(interface, header);
        network_packet_queue_append(&socket->receive_queue, packet);
        linux_wait_queue_wake(&socket->common.queue, LINUX_WAKE_ALL);
    }
}

static int readable(open_file_t *file) {
    packet_socket_t *socket = file->private_data;
    return socket->receive_queue.head != NULL;
}

static uint32_t header_skip(const packet_socket_t *socket) {
    return socket->common.type == SOCK_DGRAM ? ETHERNET_HEADER_LENGTH : 0;
}

static int64_t address_parse(const socket_address_t *address, struct sockaddr_ll *link) {
    if (address->length < offsetof(struct sockaddr_ll, sll_addr) || address->family != AF_PACKET) return -EINVAL;
    memory_set(link, 0, sizeof(*link));
    memory_copy(link, address->bytes, address->length < sizeof(*link) ? address->length : sizeof(*link));
    return 0;
}

static int64_t packet_bind(open_file_t *file, const socket_address_t *address) {
    packet_socket_t *socket = file->private_data;
    struct sockaddr_ll link;
    int64_t result = address_parse(address, &link);
    if (result < 0) return result;
    if (link.sll_ifindex && !network_interface_find(link.sll_ifindex)) return -ENODEV;
    socket->interface_index = link.sll_ifindex;
    if (link.sll_protocol) socket->protocol = link.sll_protocol;
    return 0;
}

static int64_t packet_name(open_file_t *file, socket_address_t *address, int peer) {
    packet_socket_t *socket = file->private_data;
    if (peer) return -EOPNOTSUPP;
    network_interface_t *interface = network_interface_find(socket->interface_index);
    struct sockaddr_ll link = { AF_PACKET, socket->protocol, socket->interface_index, ARPHRD_ETHER, 0, 0, { 0 } };
    if (interface) {
        link.sll_hatype = interface->hardware_type;
        link.sll_halen = MAC_ADDRESS_LENGTH;
        memory_copy(link.sll_addr, interface->mac_address, MAC_ADDRESS_LENGTH);
    }
    memory_copy(address->bytes, &link, sizeof(link));
    address->length = sizeof(link);
    return 0;
}

/* SOCK_RAW sends the caller's frame as it is; SOCK_DGRAM prepends the Ethernet header for sll_addr and sll_protocol. */
static int64_t packet_send(open_file_t *file, socket_message_t *message, int flags) {
    (void)flags;
    packet_socket_t *socket = file->private_data;
    struct sockaddr_ll link = { AF_PACKET, socket->protocol, socket->interface_index, 0, 0, 0, { 0 } };
    if (message->address.length && address_parse(&message->address, &link) < 0) return -EINVAL;
    network_interface_t *interface = network_interface_find(link.sll_ifindex);
    if (!interface || interface->hardware_type != ARPHRD_ETHER) return -ENXIO;
    if (!network_interface_is_running(interface)) return -ENETDOWN;
    uint64_t length = socket_message_length(message);
    uint32_t skip = header_skip(socket);
    if (length + skip > interface->mtu + ETHERNET_HEADER_LENGTH) return -EMSGSIZE;
    if (length + skip < ETHERNET_HEADER_LENGTH || (skip && link.sll_halen < MAC_ADDRESS_LENGTH)) return -EINVAL;
    network_packet_t *packet = network_packet_allocate(0, (uint32_t)(length + skip));
    if (!packet) return -ENOBUFS;
    if (socket_message_gather(message, 0, packet->data + skip, length) < length) { network_packet_free(packet); return -EFAULT; }
    if (skip) {
        ethernet_header_t *header = (ethernet_header_t *)packet->data;
        memory_copy(header->destination, link.sll_addr, MAC_ADDRESS_LENGTH);
        memory_copy(header->source, interface->mac_address, MAC_ADDRESS_LENGTH);
        header->type = link.sll_protocol;
    }
    if (network_interface_transmit(interface, packet) < 0) return -ENOBUFS;
    return (int64_t)length;
}

static int64_t packet_receive(open_file_t *file, socket_message_t *message, int flags) {
    packet_socket_t *socket = file->private_data;
    int64_t waited = socket_wait(file, readable, flags, 0);
    if (waited < 0) return waited;
    network_packet_t *packet = socket->receive_queue.head;
    const ethernet_header_t *header = (const ethernet_header_t *)packet->data;
    uint32_t skip = header_skip(socket);
    uint64_t available = packet->length - skip, capacity = socket_message_length(message);
    uint64_t wanted = available < capacity ? available : capacity;
    if (socket_message_scatter(message, 0, packet->data + skip, wanted) < wanted) return -EFAULT;
    if (wanted < available) message->flags |= MSG_TRUNC;
    struct sockaddr_ll source = {
        AF_PACKET, header->type, packet->interface_index, ARPHRD_ETHER, (uint8_t)packet->destination_port, MAC_ADDRESS_LENGTH, { 0 },
    };
    memory_copy(source.sll_addr, header->source, MAC_ADDRESS_LENGTH);
    memory_copy(message->address.bytes, &source, sizeof(source));
    message->address.length = sizeof(source);
    int64_t result = (flags & MSG_TRUNC) ? (int64_t)available : (int64_t)wanted;
    if (!(flags & MSG_PEEK)) network_packet_free(network_packet_queue_take(&socket->receive_queue));
    return result;
}

static int64_t packet_set_option(open_file_t *file, const socket_option_t *option) {
    packet_socket_t *socket = file->private_data;
    if (option->level != SOL_SOCKET) return -ENOPROTOOPT;
    return inet_options_set(&socket->socket_options, option);
}

static int64_t packet_get_option(open_file_t *file, socket_option_t *option) {
    packet_socket_t *socket = file->private_data;
    if (option->level != SOL_SOCKET) return -ENOPROTOOPT;
    return inet_options_get(&socket->socket_options, option);
}

static int packet_poll(open_file_t *file, poll_table_t *table) {
    packet_socket_t *socket = file->private_data;
    poll_wait(table, &socket->common.queue);
    network_lock_acquire();
    int mask = POLLOUT | POLLWRNORM | (readable(file) ? POLLIN | POLLRDNORM : 0);
    network_lock_release();
    return mask;
}

static int64_t packet_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    (void)file;
    return network_interface_ioctl(request, argument);
}

static void packet_release(open_file_t *file) {
    packet_socket_t *socket = file->private_data;
    network_lock_acquire();
    for (packet_socket_t **link = &packet_sockets; *link; link = &(*link)->next)
        if (*link == socket) { *link = socket->next; break; }
    network_lock_release();
    network_packet_queue_free_all(&socket->receive_queue);
    kfree(socket);
}

static const socket_family_operations_t packet_family = {
    .bind = packet_bind, .send = packet_send, .receive = packet_receive, .name = packet_name,
    .set_option = packet_set_option, .get_option = packet_get_option, .network_stack = 1,
};

static const file_operations_t packet_operations = {
    .read = socket_file_read, .write = socket_file_write, .poll = packet_poll, .ioctl = packet_ioctl, .release = packet_release,
    .lock_free = 1,
};

int packet_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file) {
    if (type != SOCK_RAW && type != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
    if (!capable(CAP_NET_RAW)) return -EPERM;
    packet_socket_t *socket = kmalloc(sizeof(packet_socket_t));
    if (!socket) return -ENOMEM;
    memory_set(socket, 0, sizeof(packet_socket_t));
    socket->common.family = &packet_family;
    socket->common.domain = AF_PACKET;
    socket->common.type = type;
    socket->common.protocol = protocol;
    socket->protocol = (uint16_t)protocol;   // the caller passes htons(ETH_P_*)
    inet_options_initialize(&socket->socket_options, 0, PACKET_BUFFER_DEFAULT, PACKET_BUFFER_DEFAULT);
    *file = socket_file_create(&packet_operations, &socket->common, status_flags);
    if (!*file) { kfree(socket); return -ENOMEM; }
    network_lock_acquire();
    socket->next = packet_sockets;
    packet_sockets = socket;
    network_set_frame_tap(frame_received);
    network_lock_release();
    return 0;
}
