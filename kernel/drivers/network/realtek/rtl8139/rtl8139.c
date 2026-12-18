/* kernel/drivers/network/realtek/rtl8139/rtl8139.c — Realtek RTL8139 driver: receive ring buffer, four transmit buffers, interrupt driven (see docs/drivers/network.md). */
#include "drivers/network/network_driver.h"
#include "net/core/network_interface.h"
#include "hal/cpu/port_io.h"
#include "mm/heap/heap.h"
#include "net/core/net.h"
#include "lib/memory.h"
#include <stddef.h>

#define RTL8139_DEVICE_ID        0x8139

#define RTL8139_ID0              0x00
#define RTL8139_MULTICAST_HASH   0x08     /* MAR0-7: all ones accepts every multicast group */
#define RTL8139_TRANSMIT_STATUS0 0x10
#define RTL8139_TRANSMIT_ADDRESS0 0x20
#define RTL8139_RECEIVE_BUFFER_START 0x30
#define RTL8139_COMMAND          0x37
#define RTL8139_RECEIVE_READ_POINTER 0x38   /* CAPR */
#define RTL8139_INTERRUPT_MASK   0x3C
#define RTL8139_INTERRUPT_STATUS 0x3E
#define RTL8139_TRANSMIT_CONFIG  0x40
#define RTL8139_RECEIVE_CONFIG   0x44
#define RTL8139_CONFIG1          0x52
#define RTL8139_CONFIG_LOCK      0x50     /* Cfg9346: the ID registers are writable only while unlocked */
#define RTL8139_CONFIG_UNLOCK    0xC0
#define RTL8139_CONFIG_LOCKED    0x00
#define RTL8139_MEDIA_STATUS     0x58
#define RTL8139_BASIC_MODE_CONTROL 0x62

#define RTL8139_COMMAND_BUFFER_EMPTY    0x01
#define RTL8139_COMMAND_TRANSMIT_ENABLE 0x04
#define RTL8139_COMMAND_RECEIVE_ENABLE  0x08
#define RTL8139_COMMAND_RESET           0x10

#define RTL8139_RECEIVE_ACCEPT_PHYSICAL  (1u << 1)
#define RTL8139_RECEIVE_ACCEPT_MULTICAST (1u << 2)
#define RTL8139_RECEIVE_ACCEPT_BROADCAST (1u << 3)
#define RTL8139_RECEIVE_WRAP             (1u << 7)   /* frames run past the ring end instead of wrapping */
#define RTL8139_RECEIVE_DMA_UNLIMITED    (7u << 8)
#define RTL8139_TRANSMIT_DMA_2048        (7u << 8)

#define RTL8139_TRANSMIT_HOST_OWNS       (1u << 13)
#define RTL8139_RECEIVE_STATUS_OK        0x0001
#define RTL8139_MEDIA_LINK_FAIL          0x04
#define RTL8139_MEDIA_SPEED_10           0x08
#define RTL8139_BASIC_MODE_FULL_DUPLEX   (1u << 8)

#define RTL8139_TRANSMIT_SLOT_COUNT      4
#define RTL8139_RECEIVE_RING_SIZE        8192
#define RTL8139_RECEIVE_HEADER_LENGTH    4
#define RTL8139_CRC_LENGTH               4
#define RTL8139_READ_POINTER_BIAS        16   /* CAPR lags the real read offset by 16 bytes */
#define RTL8139_RECEIVE_AREA_SIZE        (RTL8139_RECEIVE_RING_SIZE + RTL8139_READ_POINTER_BIAS + NETWORK_BUFFER_SIZE)
#define RTL8139_RECEIVE_AREA_ALIGNED     ((RTL8139_RECEIVE_AREA_SIZE + 4095) & ~4095)
#define RTL8139_RESET_TIMEOUT_MICROSECONDS 100000
#define RTL8139_MEMORY_SIZE              (RTL8139_RECEIVE_AREA_ALIGNED + RTL8139_TRANSMIT_SLOT_COUNT * NETWORK_BUFFER_SIZE)
#define RTL8139_INTERRUPTS_ENABLED       0x007F   /* receive and transmit OK and error, ring overflow, link change, FIFO overflow */

typedef struct {
    const pci_device_t *pci_device;
    uint16_t io_base;
    uint16_t interrupt_mask;           /* 0 until the interrupt is attached */
    dma_buffer_t memory;
    uint16_t receive_offset;
    uint8_t  transmit_next;
    uint8_t  mac_address[MAC_ADDRESS_LENGTH];
} rtl8139_device_t;

static uint8_t  rtl8139_read8(rtl8139_device_t *device, uint16_t offset)  { return port_read8((uint16_t)(device->io_base + offset)); }
static uint16_t rtl8139_read16(rtl8139_device_t *device, uint16_t offset) { return port_read16((uint16_t)(device->io_base + offset)); }
static uint32_t rtl8139_read32(rtl8139_device_t *device, uint16_t offset) { return port_read32((uint16_t)(device->io_base + offset)); }
static void rtl8139_write8(rtl8139_device_t *device, uint16_t offset, uint8_t value)   { port_write8((uint16_t)(device->io_base + offset), value); }
static void rtl8139_write16(rtl8139_device_t *device, uint16_t offset, uint16_t value) { port_write16((uint16_t)(device->io_base + offset), value); }
static void rtl8139_write32(rtl8139_device_t *device, uint16_t offset, uint32_t value) { port_write32((uint16_t)(device->io_base + offset), value); }

/* Software reset plus full configuration; also the recovery path after a corrupt receive header. */
static int rtl8139_hardware_start(rtl8139_device_t *device) {
    rtl8139_write8(device, RTL8139_CONFIG1, 0);
    rtl8139_write8(device, RTL8139_COMMAND, RTL8139_COMMAND_RESET);
    if (!POLL_UNTIL(!(rtl8139_read8(device, RTL8139_COMMAND) & RTL8139_COMMAND_RESET), RTL8139_RESET_TIMEOUT_MICROSECONDS)) return 0;
    for (int slot = 0; slot < RTL8139_TRANSMIT_SLOT_COUNT; slot++)
        rtl8139_write32(device, (uint16_t)(RTL8139_TRANSMIT_ADDRESS0 + slot * 4),
                        (uint32_t)(device->memory.physical_address + RTL8139_RECEIVE_AREA_ALIGNED + (uint64_t)slot * NETWORK_BUFFER_SIZE));
    rtl8139_write32(device, RTL8139_RECEIVE_BUFFER_START, (uint32_t)device->memory.physical_address);
    rtl8139_write16(device, RTL8139_INTERRUPT_STATUS, 0xFFFF);
    rtl8139_write16(device, RTL8139_INTERRUPT_MASK, device->interrupt_mask);
    rtl8139_write8(device, RTL8139_COMMAND, RTL8139_COMMAND_RECEIVE_ENABLE | RTL8139_COMMAND_TRANSMIT_ENABLE);
    rtl8139_write32(device, RTL8139_MULTICAST_HASH, 0xFFFFFFFFu);
    rtl8139_write32(device, RTL8139_MULTICAST_HASH + 4, 0xFFFFFFFFu);
    rtl8139_write32(device, RTL8139_RECEIVE_CONFIG, RTL8139_RECEIVE_ACCEPT_PHYSICAL | RTL8139_RECEIVE_ACCEPT_MULTICAST |
                    RTL8139_RECEIVE_ACCEPT_BROADCAST | RTL8139_RECEIVE_WRAP | RTL8139_RECEIVE_DMA_UNLIMITED);
    rtl8139_write32(device, RTL8139_TRANSMIT_CONFIG, RTL8139_TRANSMIT_DMA_2048);
    device->receive_offset = 0;
    device->transmit_next = 0;
    return 1;
}

static void rtl8139_interrupt(void *context) {
    rtl8139_device_t *device = context;
    uint16_t causes = rtl8139_read16(device, RTL8139_INTERRUPT_STATUS);
    if (!causes || causes == 0xFFFF) return;
    rtl8139_write16(device, RTL8139_INTERRUPT_STATUS, causes);
    network_request_service();
}

static int rtl8139_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    rtl8139_device_t *device = interface->driver_context;
    uint16_t status_register = (uint16_t)(RTL8139_TRANSMIT_STATUS0 + device->transmit_next * 4);
    if (!(rtl8139_read32(device, status_register) & RTL8139_TRANSMIT_HOST_OWNS)) return -1;
    uint8_t *buffer = (uint8_t *)device->memory.virtual_address + RTL8139_RECEIVE_AREA_ALIGNED + (uint32_t)device->transmit_next * NETWORK_BUFFER_SIZE;
    uint16_t padded_length = network_copy_frame(buffer, frame, length);
    dma_memory_barrier();
    rtl8139_write32(device, status_register, padded_length);   /* clearing OWN starts the transmission */
    device->transmit_next = (uint8_t)((device->transmit_next + 1) % RTL8139_TRANSMIT_SLOT_COUNT);
    return 0;
}

static int rtl8139_poll(network_interface_t *interface, int budget) {
    rtl8139_device_t *device = interface->driver_context;
    int handled = 0;
    while (handled < budget && !(rtl8139_read8(device, RTL8139_COMMAND) & RTL8139_COMMAND_BUFFER_EMPTY)) {
        const uint8_t *header = (uint8_t *)device->memory.virtual_address + device->receive_offset;
        uint16_t status = (uint16_t)(header[0] | (header[1] << 8));
        uint16_t length = (uint16_t)(header[2] | (header[3] << 8));
        if (!(status & RTL8139_RECEIVE_STATUS_OK) || length < ETHERNET_MINIMUM_FRAME_LENGTH + RTL8139_CRC_LENGTH ||
            length > ETHERNET_MAXIMUM_FRAME_LENGTH + RTL8139_CRC_LENGTH) {
            network_driver_report_failure("rtl8139", "corrupt receive header, restarting");
            rtl8139_hardware_start(device);
            break;
        }
        network_interface_receive(interface, header + RTL8139_RECEIVE_HEADER_LENGTH, (uint16_t)(length - RTL8139_CRC_LENGTH));
        device->receive_offset = (uint16_t)(((device->receive_offset + length + RTL8139_RECEIVE_HEADER_LENGTH + 3) & ~3u) % RTL8139_RECEIVE_RING_SIZE);
        rtl8139_write16(device, RTL8139_RECEIVE_READ_POINTER, (uint16_t)(device->receive_offset - RTL8139_READ_POINTER_BIAS));
        handled++;
    }
    return handled;
}

static void rtl8139_read_link(network_interface_t *interface, network_link_t *link) {
    rtl8139_device_t *device = interface->driver_context;
    uint8_t media_status = rtl8139_read8(device, RTL8139_MEDIA_STATUS);
    link->up = !(media_status & RTL8139_MEDIA_LINK_FAIL);
    link->speed_megabits_per_second = (media_status & RTL8139_MEDIA_SPEED_10) ? 10 : 100;
    link->full_duplex = (rtl8139_read16(device, RTL8139_BASIC_MODE_CONTROL) & RTL8139_BASIC_MODE_FULL_DUPLEX) != 0;
}

/* Linux rtl8139_set_mac_address: IDR0-5 are written as two double words between unlocking and locking Cfg9346. */
static void rtl8139_write_station_address(rtl8139_device_t *device) {
    network_mac_registers_t registers = network_mac_registers(device->mac_address);
    rtl8139_write8(device, RTL8139_CONFIG_LOCK, RTL8139_CONFIG_UNLOCK);
    rtl8139_write32(device, RTL8139_ID0, registers.low);
    rtl8139_write32(device, RTL8139_ID0 + 4, registers.high);
    rtl8139_write8(device, RTL8139_CONFIG_LOCK, RTL8139_CONFIG_LOCKED);
}

static int rtl8139_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    rtl8139_device_t *device = interface->driver_context;
    memory_copy(device->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    rtl8139_write_station_address(device);
    return 0;
}

static const network_driver_operations_t rtl8139_operations = {
    .send = rtl8139_send, .poll = rtl8139_poll, .read_link = rtl8139_read_link, .set_mac_address = rtl8139_set_mac_address,
};

/* Interrupts and both DMA engines off. */
static void rtl8139_quiesce(rtl8139_device_t *device) {
    rtl8139_write16(device, RTL8139_INTERRUPT_MASK, 0);
    rtl8139_write8(device, RTL8139_COMMAND, 0);
}

static void rtl8139_release(rtl8139_device_t *device) {
    rtl8139_quiesce(device);
    pci_detach_interrupt(device->pci_device, rtl8139_interrupt, device);
    network_dma_free(&device->memory, RTL8139_MEMORY_SIZE);
    kfree(device);
}

static int rtl8139_attach(device_t *model_device, rtl8139_device_t *device) {
    if (!rtl8139_hardware_start(device)) { network_driver_report_failure("rtl8139", "reset timed out"); return -ETIMEDOUT; }
    int interrupt_driven = pci_attach_interrupt(device->pci_device, rtl8139_interrupt, device) != PCI_INTERRUPT_NONE;
    if (interrupt_driven) {
        device->interrupt_mask = RTL8139_INTERRUPTS_ENABLED;
        rtl8139_write16(device, RTL8139_INTERRUPT_MASK, device->interrupt_mask);
    }
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++)
        device->mac_address[byte_index] = rtl8139_read8(device, (uint16_t)(RTL8139_ID0 + byte_index));
    network_interface_t *interface = network_interface_register("rtl8139", device->mac_address, &rtl8139_operations, device);
    if (!interface) return -ENOMEM;
    interface->interrupt_driven = interrupt_driven;
    model_device->driver_data = device;
    return 0;
}

static int rtl8139_probe(device_t *device) {
    const pci_device_t *pci_device = pci_device_of(device);
    pci_bar_t bar;
    if (!pci_read_bar(pci_device, 0, &bar) || !bar.is_io_space) { network_driver_report_failure("rtl8139", "no I/O BAR"); return -ENODEV; }
    rtl8139_device_t *state = kmalloc(sizeof(rtl8139_device_t));
    if (!state) { network_driver_report_failure("rtl8139", "out of memory"); return -ENOMEM; }
    state->pci_device = pci_device;
    state->io_base = (uint16_t)bar.address;
    state->interrupt_mask = 0;
    if (!network_dma_allocate(RTL8139_MEMORY_SIZE, DMA_LIMIT_32_BIT, &state->memory)) {
        network_driver_report_failure("rtl8139", "out of DMA memory below 4 GB");
        kfree(state);
        return -ENOMEM;
    }
    pci_enable(pci_device, PCI_COMMAND_IO_SPACE | PCI_COMMAND_BUS_MASTER);
    int result = rtl8139_attach(device, state);
    if (result < 0) rtl8139_release(state);
    return result;
}

static int rtl8139_suspend(device_t *device) {
    rtl8139_quiesce(device->driver_data);
    return 0;
}

static int rtl8139_resume(device_t *device) {
    rtl8139_device_t *state = device->driver_data;
    if (!rtl8139_hardware_start(state)) return -ETIMEDOUT;
    rtl8139_write_station_address(state);
    return 0;
}

static void rtl8139_shutdown(device_t *device) { rtl8139_quiesce(device->driver_data); }

static const pci_device_id_t rtl8139_identifiers[] = { PCI_DEVICE_ENTRY(PCI_VENDOR_REALTEK, RTL8139_DEVICE_ID), PCI_TABLE_END };
static const device_power_operations_t rtl8139_power = { .suspend = rtl8139_suspend, .resume = rtl8139_resume };

static device_driver_t rtl8139_driver = {
    .name = "8139too", .bus = &pci_bus_type, .identifiers = rtl8139_identifiers, .probe = rtl8139_probe, .shutdown = rtl8139_shutdown, .power = &rtl8139_power,
};

void rtl8139_driver_register(void) { driver_register(&rtl8139_driver); }
