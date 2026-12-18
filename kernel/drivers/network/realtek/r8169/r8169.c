/* kernel/drivers/network/realtek/r8169/r8169.c — Realtek RTL8111/8168 and RTL8125 (Linux r8169 register layout), interrupt driven; untested (see docs/drivers/network.md). */
#include "drivers/network/network_driver.h"
#include "net/core/net.h"
#include "net/core/network_interface.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include <stddef.h>

#define R8169_MAC_ADDRESS0           0x00
#define R8169_TRANSMIT_DESCRIPTORS   0x20
#define R8169_COMMAND                0x37
#define R8168_TRANSMIT_POLL          0x38
#define R8168_INTERRUPT_MASK         0x3C
#define R8168_INTERRUPT_STATUS       0x3E
#define R8125_INTERRUPT_MASK         0x38
#define R8125_INTERRUPT_STATUS       0x3C
#define R8169_TRANSMIT_CONFIG        0x40
#define R8169_RECEIVE_CONFIG         0x44
#define R8169_CONFIG_LOCK            0x50
#define R8169_PHY_STATUS             0x6C
#define R8125_TRANSMIT_POLL          0x90
#define R8169_RECEIVE_MAXIMUM_SIZE   0xDA
#define R8169_RECEIVE_DESCRIPTORS    0xE4
#define R8169_MISCELLANEOUS          0xF0

#define R8169_COMMAND_RESET          0x10
#define R8169_COMMAND_RECEIVE_ENABLE 0x08
#define R8169_COMMAND_TRANSMIT_ENABLE 0x04
#define R8169_CONFIG_UNLOCK          0xC0
#define R8169_CONFIG_LOCKED          0x00
#define R8168_TRANSMIT_POLL_NORMAL   0x40
#define R8125_TRANSMIT_POLL_NORMAL   0x0001
#define R8169_RECEIVE_GATE_ENABLED   (1u << 19)   /* RXDV gate in MISC; set by firmware or a previous driver on 8168G and newer */

#define R8169_ACCEPT_PHYSICAL        0x02
#define R8169_ACCEPT_BROADCAST       0x08
#define R8169_ACCEPT_MULTICAST       0x04
#define R8169_MULTICAST_HASH         0x08     /* MAR0-7: all ones accepts every multicast group */
#define R8169_RECEIVE_DMA_UNLIMITED  (7u << 8)
#define R8168_RECEIVE_128_INTERRUPT  (1u << 15)
#define R8125_RECEIVE_FETCH_DEFAULT  (8u << 27)
#define R8169_TRANSMIT_DMA_UNLIMITED (7u << 8)
#define R8169_TRANSMIT_GAP_96_BITS   (3u << 24)
#define R8125_TRANSMIT_AUTO_FIFO     (1u << 7)

#define R8169_PHY_FULL_DUPLEX        0x0001
#define R8169_PHY_LINK               0x0002
#define R8169_PHY_10_MEGABITS        0x0004
#define R8169_PHY_100_MEGABITS       0x0008
#define R8169_PHY_1000_MEGABITS      0x0010
#define R8125_PHY_2500_MEGABITS      0x0400

#define R8169_DESCRIPTOR_OWNED_BY_NIC (1u << 31)
#define R8169_DESCRIPTOR_RING_END     (1u << 30)
#define R8169_DESCRIPTOR_FIRST        (1u << 29)
#define R8169_DESCRIPTOR_LAST         (1u << 28)
#define R8169_RECEIVE_ERROR           (1u << 21)
#define R8169_RECEIVE_LENGTH_MASK     0x3FFF
#define R8169_CRC_LENGTH              4

#define R8169_DESCRIPTOR_COUNT        32
#define R8169_DESCRIPTOR_AREA_SIZE    4096
#define R8169_RESET_TIMEOUT_MICROSECONDS 10000
#define R8169_MEMORY_SIZE             (R8169_DESCRIPTOR_AREA_SIZE + 2 * R8169_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE)
#define R8169_INTERRUPTS_ENABLED      0x007Fu   /* receive and transmit OK and error, no receive descriptor, link change, FIFO overflow */

typedef struct __attribute__((packed)) {
    uint32_t options1;
    uint32_t options2;
    uint64_t buffer_address;
} r8169_descriptor_t;

typedef struct {
    const pci_device_t *pci_device;
    volatile uint8_t *registers;
    int               is_8125;
    dma_buffer_t      memory;
    volatile r8169_descriptor_t *receive_descriptors;
    volatile r8169_descriptor_t *transmit_descriptors;
    uint8_t          *receive_buffers;
    uint8_t          *transmit_buffers;
    uint16_t          receive_next;
    uint16_t          transmit_next;
    uint8_t           mac_address[MAC_ADDRESS_LENGTH];
    uint8_t           interrupt_driven;
} r8169_device_t;

static uint32_t r8169_ring_end(uint16_t index) { return index == R8169_DESCRIPTOR_COUNT - 1 ? R8169_DESCRIPTOR_RING_END : 0; }

static void r8169_give_receive_descriptor(r8169_device_t *device, uint16_t index) {
    device->receive_descriptors[index].options1 = R8169_DESCRIPTOR_OWNED_BY_NIC | r8169_ring_end(index) | NETWORK_BUFFER_SIZE;
}

static int r8169_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    r8169_device_t *device = interface->driver_context;
    uint16_t index = device->transmit_next;
    volatile r8169_descriptor_t *descriptor = &device->transmit_descriptors[index];
    if (descriptor->options1 & R8169_DESCRIPTOR_OWNED_BY_NIC) return -1;
    uint16_t padded_length = network_copy_frame(device->transmit_buffers + (uint32_t)index * NETWORK_BUFFER_SIZE, frame, length);
    descriptor->options2 = 0;
    dma_memory_barrier();
    descriptor->options1 = R8169_DESCRIPTOR_OWNED_BY_NIC | R8169_DESCRIPTOR_FIRST | R8169_DESCRIPTOR_LAST | r8169_ring_end(index) | padded_length;
    device->transmit_next = (uint16_t)((index + 1) % R8169_DESCRIPTOR_COUNT);
    dma_memory_barrier();
    if (device->is_8125) mmio_write16(device->registers, R8125_TRANSMIT_POLL, R8125_TRANSMIT_POLL_NORMAL);
    else mmio_write8(device->registers, R8168_TRANSMIT_POLL, R8168_TRANSMIT_POLL_NORMAL);
    return 0;
}

static int r8169_poll(network_interface_t *interface, int budget) {
    r8169_device_t *device = interface->driver_context;
    int handled = 0;
    while (handled < budget) {
        uint16_t index = device->receive_next;
        uint32_t status = device->receive_descriptors[index].options1;
        if (status & R8169_DESCRIPTOR_OWNED_BY_NIC) break;
        uint32_t length = status & R8169_RECEIVE_LENGTH_MASK;
        int whole_frame = (status & (R8169_DESCRIPTOR_FIRST | R8169_DESCRIPTOR_LAST)) == (R8169_DESCRIPTOR_FIRST | R8169_DESCRIPTOR_LAST);
        if (whole_frame && !(status & R8169_RECEIVE_ERROR) && length > R8169_CRC_LENGTH && length <= NETWORK_BUFFER_SIZE)
            network_interface_receive(interface, device->receive_buffers + (uint32_t)index * NETWORK_BUFFER_SIZE,
                                      (uint16_t)(length - R8169_CRC_LENGTH));
        r8169_give_receive_descriptor(device, index);
        device->receive_next = (uint16_t)((index + 1) % R8169_DESCRIPTOR_COUNT);
        handled++;
    }
    return handled;
}

static void r8169_read_link(network_interface_t *interface, network_link_t *link) {
    r8169_device_t *device = interface->driver_context;
    uint16_t status = mmio_read16(device->registers, R8169_PHY_STATUS);
    link->up = (status & R8169_PHY_LINK) != 0;
    link->full_duplex = (status & R8169_PHY_FULL_DUPLEX) != 0;
    link->speed_megabits_per_second = (status & R8125_PHY_2500_MEGABITS) && device->is_8125 ? 2500
                                    : (status & R8169_PHY_1000_MEGABITS) ? 1000
                                    : (status & R8169_PHY_100_MEGABITS) ? 100
                                    : (status & R8169_PHY_10_MEGABITS) ? 10 : 0;
}

/* Linux __rtl8169_set_mac_address: MAC4 then MAC0, each flushed by a read, while Cfg9346 is unlocked. */
static void r8169_write_station_address(r8169_device_t *device) {
    network_mac_registers_t registers = network_mac_registers(device->mac_address);
    mmio_write8(device->registers, R8169_CONFIG_LOCK, R8169_CONFIG_UNLOCK);
    mmio_write32(device->registers, R8169_MAC_ADDRESS0 + 4, registers.high);
    (void)mmio_read8(device->registers, R8169_CONFIG_LOCK);
    mmio_write32(device->registers, R8169_MAC_ADDRESS0, registers.low);
    (void)mmio_read8(device->registers, R8169_CONFIG_LOCK);
    mmio_write8(device->registers, R8169_CONFIG_LOCK, R8169_CONFIG_LOCKED);
}

static int r8169_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    r8169_device_t *device = interface->driver_context;
    memory_copy(device->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    r8169_write_station_address(device);
    return 0;
}

static const network_driver_operations_t r8169_operations = {
    .send = r8169_send, .poll = r8169_poll, .read_link = r8169_read_link, .set_mac_address = r8169_set_mac_address,
};

static void r8169_disable_interrupts(r8169_device_t *device) {
    if (device->is_8125) {
        mmio_write32(device->registers, R8125_INTERRUPT_MASK, 0);
        mmio_write32(device->registers, R8125_INTERRUPT_STATUS, 0xFFFFFFFFu);
    } else {
        mmio_write16(device->registers, R8168_INTERRUPT_MASK, 0);
        mmio_write16(device->registers, R8168_INTERRUPT_STATUS, 0xFFFF);
    }
}

static uint32_t r8169_read_interrupt_status(r8169_device_t *device) {
    return device->is_8125 ? mmio_read32(device->registers, R8125_INTERRUPT_STATUS) : mmio_read16(device->registers, R8168_INTERRUPT_STATUS);
}

static void r8169_interrupt(void *context) {
    r8169_device_t *device = context;
    uint32_t causes = r8169_read_interrupt_status(device);
    if (!causes || causes == 0xFFFFu || causes == 0xFFFFFFFFu) return;
    if (device->is_8125) mmio_write32(device->registers, R8125_INTERRUPT_STATUS, causes);
    else mmio_write16(device->registers, R8168_INTERRUPT_STATUS, (uint16_t)causes);
    network_request_service();
}

static void r8169_enable_interrupts(r8169_device_t *device) {
    if (device->is_8125) mmio_write32(device->registers, R8125_INTERRUPT_MASK, R8169_INTERRUPTS_ENABLED);
    else mmio_write16(device->registers, R8168_INTERRUPT_MASK, (uint16_t)R8169_INTERRUPTS_ENABLED);
}

static int r8169_reset(r8169_device_t *device) {
    r8169_disable_interrupts(device);
    mmio_write8(device->registers, R8169_COMMAND, R8169_COMMAND_RESET);
    if (!POLL_UNTIL(!(mmio_read8(device->registers, R8169_COMMAND) & R8169_COMMAND_RESET), R8169_RESET_TIMEOUT_MICROSECONDS)) return 0;
    uint32_t miscellaneous = mmio_read32(device->registers, R8169_MISCELLANEOUS);
    if (miscellaneous & R8169_RECEIVE_GATE_ENABLED)
        mmio_write32(device->registers, R8169_MISCELLANEOUS, miscellaneous & ~R8169_RECEIVE_GATE_ENABLED);
    return 1;
}

static void r8169_write_ring_address(r8169_device_t *device, uint32_t offset, uint64_t physical_address) {
    mmio_write32(device->registers, offset + 4, (uint32_t)(physical_address >> 32));
    mmio_write32(device->registers, offset, (uint32_t)physical_address);
}

static int r8169_allocate_rings(r8169_device_t *device) {
    dma_buffer_t memory;
    if (!network_dma_allocate(R8169_MEMORY_SIZE, DMA_LIMIT_32_BIT, &memory)) return 0;
    device->memory = memory;
    device->receive_descriptors = (volatile r8169_descriptor_t *)memory.virtual_address;
    device->transmit_descriptors = (volatile r8169_descriptor_t *)((uint8_t *)memory.virtual_address + R8169_DESCRIPTOR_AREA_SIZE / 2);
    device->receive_buffers = (uint8_t *)memory.virtual_address + R8169_DESCRIPTOR_AREA_SIZE;
    device->transmit_buffers = device->receive_buffers + R8169_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE;
    return 1;
}

/* Gives every descriptor its buffer and tells the NIC where the rings are; also the resume path. */
static void r8169_program_rings(r8169_device_t *device) {
    uint32_t buffers_size = R8169_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE;
    uint64_t receive_buffers_physical = device->memory.physical_address + R8169_DESCRIPTOR_AREA_SIZE;
    for (uint16_t index = 0; index < R8169_DESCRIPTOR_COUNT; index++) {
        device->receive_descriptors[index].buffer_address = receive_buffers_physical + (uint64_t)index * NETWORK_BUFFER_SIZE;
        device->transmit_descriptors[index].buffer_address = receive_buffers_physical + buffers_size + (uint64_t)index * NETWORK_BUFFER_SIZE;
        device->transmit_descriptors[index].options1 = r8169_ring_end(index);
        r8169_give_receive_descriptor(device, index);
    }
    device->receive_next = 0;
    device->transmit_next = 0;
    dma_memory_barrier();
    r8169_write_ring_address(device, R8169_TRANSMIT_DESCRIPTORS, device->memory.physical_address + R8169_DESCRIPTOR_AREA_SIZE / 2);
    r8169_write_ring_address(device, R8169_RECEIVE_DESCRIPTORS, device->memory.physical_address);
}

static void r8169_start(r8169_device_t *device) {
    uint32_t receive_config = R8169_RECEIVE_DMA_UNLIMITED | R8169_ACCEPT_PHYSICAL | R8169_ACCEPT_MULTICAST | R8169_ACCEPT_BROADCAST;
    uint32_t transmit_config = R8169_TRANSMIT_DMA_UNLIMITED | R8169_TRANSMIT_GAP_96_BITS;
    if (device->is_8125) { receive_config |= R8125_RECEIVE_FETCH_DEFAULT; transmit_config |= R8125_TRANSMIT_AUTO_FIFO; }
    else receive_config |= R8168_RECEIVE_128_INTERRUPT;
    mmio_write8(device->registers, R8169_COMMAND, R8169_COMMAND_TRANSMIT_ENABLE | R8169_COMMAND_RECEIVE_ENABLE);
    mmio_write32(device->registers, R8169_MULTICAST_HASH + 4, 0xFFFFFFFFu);   // Linux rtl_set_rx_mode writes the high half first
    mmio_write32(device->registers, R8169_MULTICAST_HASH, 0xFFFFFFFFu);
    mmio_write32(device->registers, R8169_RECEIVE_CONFIG, receive_config);
    mmio_write32(device->registers, R8169_TRANSMIT_CONFIG, transmit_config);
}

static void r8169_bring_up(r8169_device_t *device) {
    mmio_write8(device->registers, R8169_CONFIG_LOCK, R8169_CONFIG_UNLOCK);
    mmio_write16(device->registers, R8169_RECEIVE_MAXIMUM_SIZE, NETWORK_BUFFER_SIZE);
    r8169_program_rings(device);
    r8169_start(device);
    mmio_write8(device->registers, R8169_CONFIG_LOCK, R8169_CONFIG_LOCKED);
    if (device->interrupt_driven) r8169_enable_interrupts(device);
}

static void r8169_release(r8169_device_t *device) {
    r8169_reset(device);
    pci_detach_interrupt(device->pci_device, r8169_interrupt, device);
    if (device->memory.physical_address) network_dma_free(&device->memory, R8169_MEMORY_SIZE);
    kfree(device);
}

static int r8169_attach(device_t *model_device, r8169_device_t *device, const char *driver_name) {
    if (!r8169_reset(device)) { network_driver_report_failure(driver_name, "reset timed out"); return -ETIMEDOUT; }
    if (!r8169_allocate_rings(device)) { network_driver_report_failure(driver_name, "out of DMA memory below 4 GB"); return -ENOMEM; }
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++)
        device->mac_address[byte_index] = mmio_read8(device->registers, (uint32_t)(R8169_MAC_ADDRESS0 + byte_index));
    device->interrupt_driven = pci_attach_interrupt(device->pci_device, r8169_interrupt, device) != PCI_INTERRUPT_NONE;
    r8169_bring_up(device);
    network_interface_t *interface = network_interface_register(driver_name, device->mac_address, &r8169_operations, device);
    if (!interface) return -ENOMEM;
    interface->interrupt_driven = device->interrupt_driven;
    model_device->driver_data = device;
    return 0;
}

/* driver_data: 1 for the RTL8125 family. */
static const pci_device_id_t r8169_identifiers[] = {
    PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_REALTEK, 0x8168, 0),   /* RTL8111/8168 B to H */
    PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_REALTEK, 0x8161, 0),   /* RTL8168 LOM variant */
    PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_REALTEK, 0x8125, 1),   /* RTL8125 2.5G */
    PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_REALTEK, 0x3000, 1),   /* Killer E3000 (RTL8125 based) */
    PCI_TABLE_END,
};

static int r8169_probe(device_t *device) {
    const pci_device_t *pci_device = pci_device_of(device);
    int is_8125 = (int)pci_match_of(device)->driver_data;
    const char *driver_name = is_8125 ? "r8125" : "r8168";
    r8169_device_t *state = kmalloc(sizeof(r8169_device_t));
    if (!state) { network_driver_report_failure(driver_name, "out of memory"); return -ENOMEM; }
    memory_zero(state, sizeof(r8169_device_t));
    state->pci_device = pci_device;
    state->is_8125 = is_8125;
    state->registers = network_map_registers(pci_device);
    if (!state->registers) { network_driver_report_failure(driver_name, "no register BAR"); kfree(state); return -ENODEV; }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    int result = r8169_attach(device, state, driver_name);
    if (result < 0) r8169_release(state);
    return result;
}

/* A software reset stops both DMA engines and masks the interrupts; the descriptor memory stays allocated. */
static int r8169_suspend(device_t *device) {
    return r8169_reset(device->driver_data) ? 0 : -ETIMEDOUT;
}

static int r8169_resume(device_t *device) {
    r8169_device_t *state = device->driver_data;
    if (!r8169_reset(state)) return -ETIMEDOUT;
    r8169_write_station_address(state);
    r8169_bring_up(state);
    return 0;
}

static void r8169_shutdown(device_t *device) { r8169_reset(device->driver_data); }

static const device_power_operations_t r8169_power = { .suspend = r8169_suspend, .resume = r8169_resume };

static device_driver_t r8169_driver = {
    .name = "r8169", .bus = &pci_bus_type, .identifiers = r8169_identifiers, .probe = r8169_probe, .shutdown = r8169_shutdown, .power = &r8169_power,
};

void r8169_driver_register(void) { driver_register(&r8169_driver); }
