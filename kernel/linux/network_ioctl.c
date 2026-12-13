/* kernel/linux/network_ioctl.c — SIOCGIF* and SIOCSIF* interface ioctls on any socket (see docs/linux-abi.md, "Sockets"). */
#include "socket.h"
#include "core/network_interface.h"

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
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCGIFTXQLEN  0x8942
#define TRANSMIT_QUEUE_LENGTH 1000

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

static int64_t interface_configuration(uint64_t argument) {
    if (!user_range_valid(argument, sizeof(struct interface_configuration))) return -EFAULT;
    struct interface_configuration configuration;
    memory_copy(&configuration, (const void *)argument, sizeof(configuration));
    int32_t used = 0;
    for (int position = 0; position < network_interface_count(); position++) {
        network_interface_t *interface = network_interface_at(position);
        if (!interface->has_address) continue;
        if (configuration.buffer) {
            if (used + (int32_t)sizeof(struct interface_request) > configuration.length) break;
            struct interface_request request;
            memory_set(&request, 0, sizeof(request));
            memory_copy(request.name, interface->name, NETWORK_INTERFACE_NAME_LENGTH);
            write_address(&request, interface->ipv4.address);
            if (!user_range_valid(configuration.buffer + (uint64_t)used, sizeof(request))) return -EFAULT;
            memory_copy((void *)(configuration.buffer + (uint64_t)used), &request, sizeof(request));
        }
        used += (int32_t)sizeof(struct interface_request);
    }
    ((struct interface_configuration *)argument)->length = used;
    return 0;
}

int64_t network_interface_ioctl(uint64_t request_number, uint64_t argument) {
    switch (request_number) {
    case SIOCGIFCONF: return interface_configuration(argument);
    case SIOCGIFNAME: case SIOCGIFFLAGS: case SIOCSIFFLAGS: case SIOCGIFADDR: case SIOCSIFADDR: case SIOCGIFBRDADDR:
    case SIOCGIFNETMASK: case SIOCSIFNETMASK: case SIOCGIFMETRIC: case SIOCGIFMTU: case SIOCSIFMTU: case SIOCGIFHWADDR:
    case SIOCGIFINDEX: case SIOCGIFTXQLEN:
        break;
    default:
        return -ENOTTY;
    }
    if (!user_range_valid(argument, sizeof(struct interface_request))) return -EFAULT;
    struct interface_request request;
    memory_copy(&request, (const void *)argument, sizeof(request));
    request.name[NETWORK_INTERFACE_NAME_LENGTH - 1] = '\0';
    network_interface_t *interface = request_number == SIOCGIFNAME ? network_interface_find(request.integer)
                                                                   : network_interface_find_by_name(request.name);
    if (!interface) return -ENODEV;
    int setting = request_number == SIOCSIFFLAGS || request_number == SIOCSIFADDR || request_number == SIOCSIFNETMASK ||
                  request_number == SIOCSIFMTU;
    if (setting && linux_current_process()->uid != 0) return -EPERM;
    switch (request_number) {
    case SIOCGIFNAME:    memory_copy(request.name, interface->name, NETWORK_INTERFACE_NAME_LENGTH); break;
    case SIOCGIFINDEX:   request.integer = interface->index; break;
    case SIOCGIFFLAGS:   request.flags = (int16_t)network_interface_flags(interface); break;
    case SIOCGIFMTU:     request.integer = (int32_t)interface->mtu; break;
    case SIOCGIFMETRIC:  request.integer = 0; break;
    case SIOCGIFTXQLEN:  request.integer = TRANSMIT_QUEUE_LENGTH; break;
    case SIOCGIFHWADDR:
        memory_set(&request.hardware_address, 0, sizeof(request.hardware_address));
        request.hardware_address.family = interface->hardware_type;
        if (interface->hardware_type == ARPHRD_ETHER) memory_copy(request.hardware_address.data, interface->mac_address, MAC_ADDRESS_LENGTH);
        break;
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR:
        if (!interface->has_address) return -EADDRNOTAVAIL;
        write_address(&request, request_number == SIOCGIFADDR ? interface->ipv4.address
                                : request_number == SIOCGIFNETMASK ? ip4_prefix_mask(interface->ipv4.prefix_length)
                                : interface->ipv4.broadcast);
        break;
    case SIOCSIFFLAGS:
        if (network_interface_set_up(interface, (request.flags & IFF_UP) != 0) < 0) return -EINVAL;
        return 0;
    case SIOCSIFMTU:
        return network_interface_set_mtu(interface, (uint32_t)request.integer) < 0 ? -EINVAL : 0;
    case SIOCSIFADDR:
        if (request.address.sin_family != AF_INET) return -EINVAL;
        if (!request.address.sin_addr) { network_interface_clear_address(interface); return 0; }
        // Linux resets the netmask to the address class when the address changes.
        network_interface_set_address(interface, request.address.sin_addr, classful_prefix(request.address.sin_addr), 0x80, 0, 0);
        return 0;
    case SIOCSIFNETMASK: {
        if (!interface->has_address) return -EADDRNOTAVAIL;
        uint32_t mask = ntohl(request.address.sin_addr), prefix = 0;
        while (prefix < 32 && (mask & (0x80000000u >> prefix))) prefix++;
        if (prefix < 32 && (mask << prefix)) return -EINVAL;
        network_interface_set_address(interface, interface->ipv4.address, (uint8_t)prefix, interface->ipv4.flags, 0, 0);
        return 0;
    }
    }
    memory_copy((void *)argument, &request, sizeof(request));
    return 0;
}
