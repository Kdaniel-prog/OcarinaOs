/* kernel/compatibility/linux/network/network_ioctl.c — SIOCGIF* and SIOCSIF* interface ioctls on any socket (see docs/kernel/linux-abi.md, "Sockets"). */
#include "socket.h"
#include "net/core/network_interface.h"
#include "net/core/network_lock.h"
#include "mm/heap/heap.h"
#include <stddef.h>

/* linux/sockios.h */
#define SIOCGIFNAME    0x8910
#define SIOCGIFCONF    0x8912
#define SIOCGIFFLAGS   0x8913
#define SIOCSIFFLAGS   0x8914
#define SIOCGIFADDR    0x8915
#define SIOCSIFADDR    0x8916
#define SIOCGIFBRDADDR 0x8919
#define SIOCGIFNETMASK 0x891B
#define SIOCSIFNETMASK 0x891C
#define SIOCGIFMETRIC  0x891D
#define SIOCGIFMTU     0x8921
#define SIOCSIFMTU     0x8922
#define SIOCSIFHWADDR  0x8924
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCGIFTXQLEN  0x8942

struct interface_request {
    char name[NETWORK_INTERFACE_NAME_LENGTH];
    union {
        struct sockaddr_in address;
        struct { uint16_t family; uint8_t data[14]; } hardware_address;
        int16_t flags;
        int32_t integer;
        uint8_t padding[24];
    };
};

struct interface_configuration {
    int32_t  length;
    uint32_t padding;
    uint64_t buffer;
};

static void write_address(struct interface_request *request, ip4_t address) {
    request->address = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr = address };
}

static uint8_t classful_prefix(ip4_t address) {
    uint32_t host = ntohl(address);
    return (host >> 31) == 0 ? 8 : (host >> 30) == 2 ? 16 : 24;
}

/* Under the network lock: fills at most capacity records and returns how many interfaces have an address. */
static uint32_t address_records_collect(struct interface_request *records, uint32_t capacity) {
    uint32_t found = 0;
    for (int position = 0; position < network_interface_count(); position++) {
        const network_interface_t *interface = network_interface_at(position);
        if (!interface->has_address) continue;
        if (found < capacity) {
            memory_set(&records[found], 0, sizeof(records[found]));
            memory_copy(records[found].name, interface->name, NETWORK_INTERFACE_NAME_LENGTH);
            write_address(&records[found], interface->ipv4.address);
        }
        found++;
    }
    return found;
}

/* The records reach user memory after the network lock: a fault takes the address-space lock, which ranks before it. */
static int64_t interface_configuration(uint64_t argument) {
    struct interface_configuration configuration;
    if (copy_from_user(&configuration, argument, sizeof(configuration)) < 0) return -EFAULT;
    uint32_t capacity = configuration.buffer && configuration.length > 0 ? (uint32_t)configuration.length / sizeof(struct interface_request) : 0;
    network_lock_acquire();
    if (capacity > (uint32_t)network_interface_count()) capacity = (uint32_t)network_interface_count();
    struct interface_request *records = capacity ? kmalloc(capacity * sizeof(struct interface_request)) : NULL;
    uint32_t found = capacity && !records ? 0 : address_records_collect(records, capacity);
    network_lock_release();
    if (capacity && !records) return -ENOMEM;
    uint32_t copied = found < capacity ? found : capacity;
    int64_t result = copied && copy_to_user(configuration.buffer, records, copied * sizeof(struct interface_request)) < 0 ? -EFAULT : 0;
    kfree(records);
    if (result < 0) return result;
    int32_t used = (int32_t)((configuration.buffer ? copied : found) * sizeof(struct interface_request));
    return put_user(used, argument + offsetof(struct interface_configuration, length));
}


/* SIOCSIF*: root only, as Linux requires CAP_NET_ADMIN. */
static int64_t interface_request_set(network_interface_t *interface, uint64_t request_number, const struct interface_request *request) {
    if (!capable(CAP_NET_ADMIN)) return -EPERM;
    switch (request_number) {
    case SIOCSIFFLAGS:
        return network_interface_set_up(interface, (request->flags & IFF_UP) != 0);
    case SIOCSIFMTU:
        return network_interface_set_mtu(interface, (uint32_t)request->integer) < 0 ? -EINVAL : 0;
    case SIOCSIFHWADDR:   // Linux dev_set_mac_address_user: sa_family must match the device type
        if (request->hardware_address.family != interface->hardware_type) return -EINVAL;
        return network_interface_set_mac_address(interface, request->hardware_address.data);
    case SIOCSIFADDR: {
        ip4_t address = request->address.sin_addr;
        if (request->address.sin_family != AF_INET) return -EINVAL;
        if (!address) { network_interface_clear_address(interface); return 0; }
        // Linux resets the netmask to the address class when the address changes.
        network_interface_set_address(interface, &(network_address_request_t){ address, classful_prefix(address), 0x80, 0, 0 });
        return 0;
    }
    default: {   // SIOCSIFNETMASK
        if (!interface->has_address) return -EADDRNOTAVAIL;
        uint32_t mask = ntohl(request->address.sin_addr), prefix = 0;
        while (prefix < 32 && (mask & (0x80000000u >> prefix))) prefix++;
        if (prefix < 32 && (mask << prefix)) return -EINVAL;
        network_interface_set_address(interface,
            &(network_address_request_t){ interface->ipv4.address, (uint8_t)prefix, interface->ipv4.flags, 0, 0 });
        return 0;
    }
    }
}

/* SIOCGIF*: fills in the request for the caller. */
static int64_t interface_request_get(network_interface_t *interface, uint64_t request_number, struct interface_request *request) {
    switch (request_number) {
    case SIOCGIFNAME:    memory_copy(request->name, interface->name, NETWORK_INTERFACE_NAME_LENGTH); return 0;
    case SIOCGIFINDEX:   request->integer = interface->index; return 0;
    case SIOCGIFFLAGS:   request->flags = (int16_t)network_interface_flags(interface); return 0;
    case SIOCGIFMTU:     request->integer = (int32_t)interface->mtu; return 0;
    case SIOCGIFMETRIC:  request->integer = 0; return 0;
    case SIOCGIFTXQLEN:  request->integer = TRANSMIT_QUEUE_LENGTH; return 0;
    case SIOCGIFHWADDR:
        memory_set(&request->hardware_address, 0, sizeof(request->hardware_address));
        request->hardware_address.family = interface->hardware_type;
        if (interface->hardware_type == ARPHRD_ETHER) memory_copy(request->hardware_address.data, interface->mac_address, MAC_ADDRESS_LENGTH);
        return 0;
    default:             // SIOCGIFADDR, SIOCGIFNETMASK, SIOCGIFBRDADDR
        if (!interface->has_address) return -EADDRNOTAVAIL;
        write_address(request, request_number == SIOCGIFADDR ? interface->ipv4.address
                               : request_number == SIOCGIFNETMASK ? ip4_prefix_mask(interface->ipv4.prefix_length)
                               : interface->ipv4.broadcast);
        return 0;
    }
}

int64_t network_interface_ioctl(uint64_t request_number, uint64_t argument) {
    int setting;
    switch (request_number) {
    case SIOCGIFCONF: return interface_configuration(argument);
    case SIOCGIFNAME: case SIOCGIFFLAGS: case SIOCGIFADDR: case SIOCGIFBRDADDR: case SIOCGIFNETMASK: case SIOCGIFMETRIC:
    case SIOCGIFMTU: case SIOCGIFHWADDR: case SIOCGIFINDEX: case SIOCGIFTXQLEN:
        setting = 0;
        break;
    case SIOCSIFFLAGS: case SIOCSIFADDR: case SIOCSIFNETMASK: case SIOCSIFMTU: case SIOCSIFHWADDR:
        setting = 1;
        break;
    default:
        return -ENOTTY;
    }
    struct interface_request request;
    if (copy_from_user(&request, argument, sizeof(request)) < 0) return -EFAULT;
    request.name[NETWORK_INTERFACE_NAME_LENGTH - 1] = '\0';
    network_lock_acquire();
    network_interface_t *interface = request_number == SIOCGIFNAME ? network_interface_find(request.integer)
                                                                   : network_interface_find_by_name(request.name);
    int64_t result = !interface ? -ENODEV : setting ? interface_request_set(interface, request_number, &request)
                                                    : interface_request_get(interface, request_number, &request);
    network_lock_release();
    if (result < 0 || setting) return result;
    return copy_to_user(argument, &request, sizeof(request));
}
