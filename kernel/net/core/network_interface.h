/* kernel/net/core/network_interface.h — network interfaces: drivers register here, the stack sends and receives here (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include "net.h"
#include "device/device.h"

#define NETWORK_INTERFACE_MAXIMUM      32       /* lo + 31 devices */
#define NETWORK_INTERFACE_NAME_LENGTH  16
#define ETHERNET_MINIMUM_FRAME_LENGTH  60
#define ETHERNET_MAXIMUM_FRAME_LENGTH  1514
#define ETHERNET_MTU                   1500
#define LOOPBACK_MTU                   65536
#define NETWORK_INTERFACE_POLL_BUDGET  16
#define NETWORK_TRANSMIT_BACKLOG_MAXIMUM 256   /* frames held while the driver ring is full */

/* Linux interface flags (linux/if.h) and hardware types (linux/if_arp.h). */
#define IFF_UP         0x1
#define IFF_BROADCAST  0x2
#define IFF_LOOPBACK   0x8
#define IFF_RUNNING    0x40
#define IFF_MULTICAST  0x1000
#define IFF_LOWER_UP   0x10000
#define ARPHRD_ETHER     1
#define ARPHRD_LOOPBACK  772

typedef struct network_interface network_interface_t;

typedef struct {
    int      up;
    int      full_duplex;
    uint32_t speed_megabits_per_second;   /* 0 = unknown */
} network_link_t;

/* Driver callbacks. poll() hands at most `budget` frames to network_interface_receive() and returns how many it handled. */
typedef struct {
    int  (*send)(network_interface_t *interface, const uint8_t *frame, uint16_t length);
    int  (*poll)(network_interface_t *interface, int budget);
    void (*read_link)(network_interface_t *interface, network_link_t *link);
    int  (*set_up)(network_interface_t *interface, int up);   /* optional: the device opens or closes itself; may sleep */
    /* Optional: programs a new station address into the receive filter; 0 or a negative errno. */
    int  (*set_mac_address)(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]);
} network_driver_operations_t;

/* Counters in the order of Linux struct rtnl_link_stats64 (the first eight fields). */
typedef struct {
    uint64_t receive_packets, transmit_packets, receive_bytes, transmit_bytes;
    uint64_t receive_errors, transmit_errors, receive_dropped, transmit_dropped;
} network_statistics_t;

/* The IPv4 address of an interface (one per interface); lifetimes in milliseconds, 0 = forever. */
typedef struct {
    ip4_t    address;
    ip4_t    broadcast;
    uint8_t  prefix_length;
    uint8_t  scope;            // Linux RT_SCOPE_*: 0 universe, 254 host
    uint32_t flags;            // Linux IFA_F_*
    uint64_t valid_until;
    uint64_t preferred_until;
    uint64_t created;
    uint64_t updated;
} network_address_t;

struct dhcp_client;
struct ipv6_interface;

struct network_interface {
    int                                index;         /* Linux ifindex: lo = 1, then one increasing space shared with the Linux driver shim */
    char                               name[NETWORK_INTERFACE_NAME_LENGTH];
    const char                        *driver_name;
    uint8_t                            mac_address[MAC_ADDRESS_LENGTH];
    uint8_t                            permanent_mac_address[MAC_ADDRESS_LENGTH];   /* burned in, IFLA_PERM_ADDRESS */
    uint16_t                           hardware_type;
    uint32_t                           mtu;
    uint32_t                           administrative_flags;   /* IFF_UP and the static capability flags */
    network_link_t                     link;
    uint32_t                           carrier_changes;
    const network_driver_operations_t *operations;
    void                              *driver_context;
    int                                polling;
    int                                interrupt_driven;   /* interrupts for received frames, link changes and freed transmit slots; 0 = polled every tick */
    int                                has_address;
    network_address_t                  ipv4;
    network_statistics_t               statistics;
    network_packet_queue_t             transmit_backlog;   /* frames the full driver ring refused, sent first */
    struct dhcp_client                *dhcp;          /* allocated when DHCP first runs on the interface */
    struct ipv6_interface             *ipv6;          /* IPv6 addresses and autoconfiguration, allocated when the interface first runs */
    device_t                           device;        /* /sys/class/net/<name> */
};

/* network_device.c: the net class device, below the device whose probe registers the interface (virtual for lo). */
void network_interface_device_add(network_interface_t *interface);

typedef void (*network_receive_handler_t)(network_interface_t *interface, const uint8_t *frame, uint32_t length);

/* What a driver registers; name NULL takes the next eth<N>. */
typedef struct {
    const char                        *driver_name;
    const char                        *name;
    const uint8_t                     *mac_address;
    const network_driver_operations_t *operations;
    void                              *driver_context;
} network_interface_description_t;

network_interface_t *network_interface_add(const network_interface_description_t *description);
network_interface_t *network_interface_register(const char *driver_name, const uint8_t mac_address[MAC_ADDRESS_LENGTH],
                                                const network_driver_operations_t *operations, void *driver_context);
/* Removes a device interface: address, routes, DHCP client and queued frames go, RTM_DELLINK is announced, the memory is freed. */
void network_interface_unregister(network_interface_t *interface);
/* SIOCSIFHWADDR and RTM_NEWLINK IFLA_ADDRESS (Linux dev_set_mac_address): 0, -EOPNOTSUPP or -EADDRNOTAVAIL for a multicast or zero address. */
int  network_interface_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]);
/* The next free Linux ifindex, for devices that are not interfaces of this stack (Linux radiotap monitors); -1 when exhausted. */
int  network_interface_allocate_index(void);
network_interface_t *network_interface_loopback(void);
void network_interface_set_receive_handler(network_receive_handler_t handler);
/* Driver context: the frame is only valid during the call. */
void network_interface_receive(network_interface_t *interface, const uint8_t *frame, uint32_t length);
/* Any thread: copies the frame for the network thread (drivers that receive while the stack transmits). */
void network_interface_receive_deferred(network_interface_t *interface, const uint8_t *frame, uint32_t length);
/* Network thread: hands every deferred frame (and looped-back packet) to the receive handler; returns how many. */
int  network_interface_process_deferred(void);

/* Takes the packet (a whole Ethernet frame); 0 = queued, -1 = dropped. */
int  network_interface_transmit(network_interface_t *interface, network_packet_t *packet);
/* Both return how many frames were received; budget_exhausted reports an interface that may hold more. */
int  network_interface_poll_all(int *budget_exhausted);
/* Retries every interface's transmit backlog; drivers interrupt when ring slots free up (see interrupt_driven). */
void network_interface_flush_transmit_all(void);
/* Re-reads every link; a change calls network_interface_changed(). */
void network_interface_refresh_links(void);

uint32_t network_interface_flags(const network_interface_t *interface);   /* Linux IFF_* as reported to userspace */
int  network_interface_is_running(const network_interface_t *interface);  /* administratively up with carrier */
/* 0 or a negative errno; a driver set_up() may sleep and remove the interface, so callers must not use it afterwards. */
int  network_interface_set_up(network_interface_t *interface, int up);
/* The device itself went up or down (Linux dev_open, dev_close): records IFF_UP and announces the change. */
void network_interface_set_administrative_up(network_interface_t *interface, int up);
int  network_interface_set_mtu(network_interface_t *interface, uint32_t mtu);
/* An address to set; lifetimes in seconds, 0 = forever. */
typedef struct {
    ip4_t    address;
    uint8_t  prefix_length;
    uint32_t flags;   /* IFA_F_* */
    uint32_t valid_lifetime;
    uint32_t preferred_lifetime;
} network_address_request_t;

/* Sets the one IPv4 address with its subnet route. */
void network_interface_set_address(network_interface_t *interface, const network_address_request_t *request);
void network_interface_clear_address(network_interface_t *interface);

int  network_interface_count(void);
network_interface_t *network_interface_at(int position);
network_interface_t *network_interface_find(int index);
network_interface_t *network_interface_find_by_name(const char *name);
/* The interface that owns address as its IPv4 address, NULL if none. */
network_interface_t *network_interface_find_by_address(ip4_t address);

/* What changed, for network_interface_changed (implemented by the stack in net.c). */
typedef enum {
    NETWORK_CHANGE_LINK,
    NETWORK_CHANGE_ADDRESS_ADDED,
    NETWORK_CHANGE_ADDRESS_REMOVED,
    NETWORK_CHANGE_REMOVED,
} network_change_t;
void network_interface_changed(network_interface_t *interface, network_change_t change);
/* One extra listener for every change (the netlink sockets); NULL removes it. */
typedef void (*network_change_observer_t)(network_interface_t *interface, network_change_t change);
void network_interface_set_change_observer(network_change_observer_t observer);
/* Network thread: sees every received Ethernet frame before the protocols (the AF_PACKET sockets); set once. */
typedef void (*network_frame_tap_t)(network_interface_t *interface, const uint8_t *frame, uint32_t length);
void network_set_frame_tap(network_frame_tap_t tap);
