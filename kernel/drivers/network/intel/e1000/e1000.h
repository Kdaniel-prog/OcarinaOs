/* kernel/drivers/network/intel/e1000/e1000.h — Intel e1000-family core (legacy descriptor rings), shared by the e1000 and e1000e drivers. */
#pragma once
#include <stdint.h>
#include "drivers/network/network_driver.h"
#include "net/core/net.h"

#define E1000_CTRL           0x0000
#define E1000_STATUS         0x0008
#define E1000_EECD           0x0010
#define E1000_CTRL_EXT       0x0018
#define E1000_MDIC           0x0020
#define E1000_ICR            0x00C0
#define E1000_IMS            0x00D0
#define E1000_IMC            0x00D8
#define E1000_RCTL           0x0100
#define E1000_TCTL           0x0400
#define E1000_TIPG           0x0410
#define E1000_TDLEN          0x3808

#define E1000_CTRL_GIO_MASTER_DISABLE  (1u << 2)
#define E1000_CTRL_LRST                (1u << 3)
#define E1000_CTRL_ASDE                (1u << 5)
#define E1000_CTRL_SLU                 (1u << 6)
#define E1000_CTRL_ILOS                (1u << 7)
#define E1000_CTRL_RST                 (1u << 26)
#define E1000_CTRL_PHY_RST             (1u << 31)

#define E1000_STATUS_FD                (1u << 0)
#define E1000_STATUS_LU                (1u << 1)
#define E1000_STATUS_GIO_MASTER_ENABLE (1u << 19)

#define E1000_TCTL_PSP                 (1u << 3)

#define E1000_RESET_TIMEOUT_MICROSECONDS 100000

typedef struct e1000_device {
    const pci_device_t *pci_device;
    volatile uint8_t *registers;
    volatile struct e1000_receive_descriptor  *receive_descriptors;
    volatile struct e1000_transmit_descriptor *transmit_descriptors;
    uint8_t *receive_buffers;
    uint8_t *transmit_buffers;
    uint16_t receive_next;
    uint16_t transmit_next;
    uint64_t memory_physical;   /* descriptor rings and buffers in one DMA block */
    uint8_t  mac_address[MAC_ADDRESS_LENGTH];   /* the station address in receive address 0 */
    pci_interrupt_mode_t interrupt_mode;
    int      link_event_pending;   /* set by the link-change interrupt, consumed in the network thread */
    /* Optional: runs in the network thread after a link change, before the link is read (PHY work that may sleep). */
    void   (*link_event)(struct e1000_device *device);
} e1000_device_t;

static inline uint32_t e1000_read(e1000_device_t *device, uint32_t offset) { return mmio_read32(device->registers, offset); }
static inline void e1000_write(e1000_device_t *device, uint32_t offset, uint32_t value) { mmio_write32(device->registers, offset, value); }

void e1000_disable_interrupts(e1000_device_t *device);
/* The link speed in STATUS: 10, 100 or 1000. */
uint32_t e1000_link_speed_megabits(uint32_t status);
void e1000_set_link_up(e1000_device_t *device);
/* Asks the network thread to run the link_event hook, as a link-change interrupt does (probe and resume). */
void e1000_request_link_event(e1000_device_t *device);
/* Sets up the rings and the interrupt, then registers the interface; returns 0 (everything released) on failure. */
int  e1000_start(e1000_device_t *device, const char *driver_name);
/* Before an I219 reset with descriptors in flight (Linux e1000_flush_desc_rings). */
void e1000_flush_transmit_ring(e1000_device_t *device);
void e1000_flush_receive_ring(e1000_device_t *device);
/* Stops receive, transmit and interrupts (suspend and shutdown). */
void e1000_quiesce(e1000_device_t *device);
/* After a chip-specific reset: programs the station address, rings and interrupts again (resume). */
void e1000_restore(e1000_device_t *device);
