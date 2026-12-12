/* kernel/net/core/network_interface.h — network interfaces: drivers register here, the stack sends and receives here (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>

#define NETWORK_INTERFACE_MAXIMUM      8
#define NETWORK_INTERFACE_NAME_LENGTH  16
#define MAC_ADDRESS_LENGTH             6
#define ETHERNET_MINIMUM_FRAME_LENGTH  60
#define ETHERNET_MAXIMUM_FRAME_LENGTH  1514
#define NETWORK_INTERFACE_POLL_BUDGET  16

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
} network_driver_operations_t;

struct network_interface {
    int                                index;
    char                               name[NETWORK_INTERFACE_NAME_LENGTH];
    const char                        *driver_name;
    uint8_t                            mac_address[MAC_ADDRESS_LENGTH];
    network_link_t                     link;
    const network_driver_operations_t *operations;
    void                              *driver_context;
    int                                polling;
    int                                interrupt_driven;   /* 0 = the network thread polls it every tick */
};

typedef void (*network_receive_handler_t)(network_interface_t *interface, const uint8_t *frame, uint16_t length);

network_interface_t *network_interface_register(const char *driver_name, const uint8_t mac_address[MAC_ADDRESS_LENGTH],
                                                const network_driver_operations_t *operations, void *driver_context);
void network_interface_set_receive_handler(network_receive_handler_t handler);
void network_interface_receive(network_interface_t *interface, const uint8_t *frame, uint16_t length);

int  network_interface_send(network_interface_t *interface, const uint8_t *frame, uint16_t length);
/* Both return how many frames were received; budget_exhausted reports an interface that may hold more. */
int  network_interface_poll(network_interface_t *interface);
int  network_interface_poll_all(int *budget_exhausted);
void network_interface_refresh_link(network_interface_t *interface);

int  network_interface_count(void);
network_interface_t *network_interface_at(int index);
network_interface_t *network_interface_first_with_link(void);
