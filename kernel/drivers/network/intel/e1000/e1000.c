/* kernel/drivers/network/intel/e1000/e1000.c — Intel 8254x (e1000) driver plus the legacy-descriptor core shared with e1000e (see docs/drivers/network.md). */
#include "e1000.h"
#include "net/core/network_interface.h"
#include "mm/heap/heap.h"
#include "net/core/net.h"
#include "lib/memory.h"
#include <stddef.h>

#define E1000_RDBAL          0x2800
#define E1000_RDBAH          0x2804
#define E1000_RDLEN          0x2808
#define E1000_RDH            0x2810
#define E1000_RDT            0x2818
#define E1000_TDBAL          0x3800
#define E1000_TDBAH          0x3804
#define E1000_TDH            0x3810
#define E1000_TDT            0x3818
#define E1000_MTA            0x5200
#define E1000_RAL0           0x5400
#define E1000_RAH0           0x5404
#define E1000_IVAR           0x00E4

#define E1000_MTA_ENTRIES             128
#define E1000_RAH_ADDRESS_VALID       (1u << 31)
#define E1000_STATUS_SPEED_SHIFT      6
#define E1000_STATUS_SPEED_MASK       3u

#define E1000_RCTL_EN                 (1u << 1)
#define E1000_RCTL_MPE                (1u << 4)     /* every multicast frame: IPv6 neighbour discovery and MLD */
#define E1000_RCTL_BAM                (1u << 15)
#define E1000_RCTL_SECRC              (1u << 26)
#define E1000_TCTL_EN                 (1u << 1)
#define E1000_TCTL_COLLISION_THRESHOLD (0x10u << 4)
#define E1000_TCTL_COLLISION_DISTANCE  (0x40u << 12)
#define E1000_TIPG_IEEE_COPPER        0x0060200Au   /* IPGT 10, IPGR1 8, IPGR2 6 */

#define E1000_TRANSMIT_COMMAND_EOP    0x01
#define E1000_TRANSMIT_COMMAND_IFCS   0x02
#define E1000_TRANSMIT_COMMAND_RS     0x08
#define E1000_DESCRIPTOR_DONE         0x01
#define E1000_RECEIVE_END_OF_PACKET   0x02

#define E1000_RXDCTL                  0x2828
#define E1000_RXDCTL_THRESHOLDS_MASK  0x00003FFFu
#define E1000_RXDCTL_FLUSH_THRESHOLDS (0x1Fu | 1u << 8 | 1u << 24)   /* prefetch 31, host 1, unit: descriptors */
#define E1000_FLUSH_FRAME_LENGTH      512
#define E1000_FLUSH_SETTLE_MICROSECONDS 250

#define E1000_RECEIVE_DESCRIPTOR_COUNT  32
#define E1000_TRANSMIT_DESCRIPTOR_COUNT 32
#define E1000_DESCRIPTOR_AREA_SIZE      4096

#define E1000_INTERRUPT_TRANSMIT_DONE        (1u << 0)   /* frees ring slots for the stack's transmit backlog */
#define E1000_INTERRUPT_LINK_CHANGE          (1u << 2)
#define E1000_INTERRUPT_RECEIVE_LOW          (1u << 4)
#define E1000_INTERRUPT_RECEIVE_OVERRUN      (1u << 6)
#define E1000_INTERRUPT_RECEIVE_TIMER        (1u << 7)
#define E1000_INTERRUPT_RECEIVE_QUEUE_0      (1u << 20)   /* 82574 MSI-X causes */
#define E1000_INTERRUPT_TRANSMIT_QUEUE_0     (1u << 22)
#define E1000_INTERRUPT_OTHER                (1u << 24)
#define E1000_INTERRUPTS_ENABLED             (E1000_INTERRUPT_TRANSMIT_DONE | E1000_INTERRUPT_LINK_CHANGE | E1000_INTERRUPT_RECEIVE_LOW | \
                                              E1000_INTERRUPT_RECEIVE_OVERRUN | E1000_INTERRUPT_RECEIVE_TIMER)
#define E1000_IVAR_ALL_CAUSES_ON_VECTOR_0    0x00088888u  /* receive 0/1, transmit 0/1 and other: valid, vector 0 */

struct e1000_receive_descriptor {
    uint64_t buffer_address;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} __attribute__((packed));

struct e1000_transmit_descriptor {
    uint64_t buffer_address;
    uint16_t length;
    uint8_t  checksum_offset;
    uint8_t  command;
    uint8_t  status;
    uint8_t  checksum_start;
    uint16_t special;
} __attribute__((packed));

static const uint32_t e1000_speeds_megabits[] = { 10, 100, 1000, 1000 };

/* Writing the causes back clears them on every family member, whichever way ICR reads behave. */
static void e1000_interrupt(void *context) {
    e1000_device_t *device = context;
    uint32_t causes = e1000_read(device, E1000_ICR);
    if (!causes) return;
    e1000_write(device, E1000_ICR, causes);
    if (causes & E1000_INTERRUPT_LINK_CHANGE) __atomic_store_n(&device->link_event_pending, 1, __ATOMIC_RELEASE);
    network_request_service();
}

void e1000_request_link_event(e1000_device_t *device) {
    __atomic_store_n(&device->link_event_pending, 1, __ATOMIC_RELEASE);
    network_request_service();
}

static void e1000_unmask_interrupts(e1000_device_t *device) {
    uint32_t causes = E1000_INTERRUPTS_ENABLED;
    if (device->interrupt_mode == PCI_INTERRUPT_MSIX) {
        // Only the 82574 has MSI-X; its causes reach a vector only through IVAR.
        e1000_write(device, E1000_IVAR, E1000_IVAR_ALL_CAUSES_ON_VECTOR_0);
        causes |= E1000_INTERRUPT_RECEIVE_QUEUE_0 | E1000_INTERRUPT_TRANSMIT_QUEUE_0 | E1000_INTERRUPT_OTHER;
    }
    e1000_write(device, E1000_IMS, causes);
}

static int e1000_enable_interrupts(e1000_device_t *device) {
    device->interrupt_mode = pci_attach_interrupt(device->pci_device, e1000_interrupt, device);
    e1000_unmask_interrupts(device);
    return device->interrupt_mode != PCI_INTERRUPT_NONE;
}

void e1000_disable_interrupts(e1000_device_t *device) {
    e1000_write(device, E1000_IMC, 0xFFFFFFFFu);
    e1000_read(device, E1000_ICR);
}

void e1000_set_link_up(e1000_device_t *device) {
    uint32_t control = e1000_read(device, E1000_CTRL);
    control |= E1000_CTRL_SLU | E1000_CTRL_ASDE;
    control &= ~(E1000_CTRL_LRST | E1000_CTRL_ILOS | E1000_CTRL_PHY_RST);
    e1000_write(device, E1000_CTRL, control);
}

/* The hardware loads receive address 0 from the EEPROM/NVM on every reset. */
static int e1000_read_mac_address(e1000_device_t *device, uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    uint32_t low = e1000_read(device, E1000_RAL0);
    uint32_t high = e1000_read(device, E1000_RAH0);
    for (int byte_index = 0; byte_index < 4; byte_index++) mac_address[byte_index] = (uint8_t)(low >> (8 * byte_index));
    mac_address[4] = (uint8_t)high;
    mac_address[5] = (uint8_t)(high >> 8);
    return (high & E1000_RAH_ADDRESS_VALID) && (low | (high & 0xFFFF));
}

static int e1000_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    e1000_device_t *device = interface->driver_context;
    volatile struct e1000_transmit_descriptor *descriptor = &device->transmit_descriptors[device->transmit_next];
    if (!(descriptor->status & E1000_DESCRIPTOR_DONE)) return -1;
    descriptor->length = network_copy_frame(device->transmit_buffers + (uint32_t)device->transmit_next * NETWORK_BUFFER_SIZE, frame, length);
    descriptor->command = E1000_TRANSMIT_COMMAND_EOP | E1000_TRANSMIT_COMMAND_IFCS | E1000_TRANSMIT_COMMAND_RS;
    descriptor->status = 0;
    device->transmit_next = (uint16_t)((device->transmit_next + 1) % E1000_TRANSMIT_DESCRIPTOR_COUNT);
    dma_memory_barrier();
    e1000_write(device, E1000_TDT, device->transmit_next);
    return 0;
}

static int e1000_poll(network_interface_t *interface, int budget) {
    e1000_device_t *device = interface->driver_context;
    int handled = 0;
    while (handled < budget) {
        volatile struct e1000_receive_descriptor *descriptor = &device->receive_descriptors[device->receive_next];
        if (!(descriptor->status & E1000_DESCRIPTOR_DONE)) break;
        if ((descriptor->status & E1000_RECEIVE_END_OF_PACKET) && !descriptor->errors && descriptor->length)
            network_interface_receive(interface, device->receive_buffers + (uint32_t)device->receive_next * NETWORK_BUFFER_SIZE,
                                      descriptor->length);
        descriptor->status = 0;
        dma_memory_barrier();
        e1000_write(device, E1000_RDT, device->receive_next);
        device->receive_next = (uint16_t)((device->receive_next + 1) % E1000_RECEIVE_DESCRIPTOR_COUNT);
        handled++;
    }
    return handled;
}

uint32_t e1000_link_speed_megabits(uint32_t status) {
    return e1000_speeds_megabits[(status >> E1000_STATUS_SPEED_SHIFT) & E1000_STATUS_SPEED_MASK];
}

static void e1000_read_link(network_interface_t *interface, network_link_t *link) {
    e1000_device_t *device = interface->driver_context;
    if (device->link_event && __atomic_exchange_n(&device->link_event_pending, 0, __ATOMIC_ACQ_REL)) device->link_event(device);
    uint32_t status = e1000_read(device, E1000_STATUS);
    link->up = (status & E1000_STATUS_LU) != 0;
    link->full_duplex = (status & E1000_STATUS_FD) != 0;
    link->speed_megabits_per_second = e1000_link_speed_megabits(status);
}

/* Receive address 0 is the station address; Linux e1000_rar_set writes the low half first and sets Address Valid last. */
static void e1000_write_station_address(e1000_device_t *device) {
    network_mac_registers_t registers = network_mac_registers(device->mac_address);
    e1000_write(device, E1000_RAL0, registers.low);
    e1000_write(device, E1000_RAH0, registers.high | E1000_RAH_ADDRESS_VALID);
}

static int e1000_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    e1000_device_t *device = interface->driver_context;
    memory_copy(device->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    e1000_write_station_address(device);
    return 0;
}

static const network_driver_operations_t e1000_operations = {
    .send = e1000_send, .poll = e1000_poll, .read_link = e1000_read_link, .set_mac_address = e1000_set_mac_address,
};

static void e1000_setup_receive_ring(e1000_device_t *device, uint64_t descriptors_physical, uint64_t buffers_physical) {
    for (int index = 0; index < E1000_RECEIVE_DESCRIPTOR_COUNT; index++)
        device->receive_descriptors[index].buffer_address = buffers_physical + (uint64_t)index * NETWORK_BUFFER_SIZE;
    e1000_write(device, E1000_RDBAL, (uint32_t)descriptors_physical);
    e1000_write(device, E1000_RDBAH, (uint32_t)(descriptors_physical >> 32));
    e1000_write(device, E1000_RDLEN, E1000_RECEIVE_DESCRIPTOR_COUNT * sizeof(struct e1000_receive_descriptor));
    e1000_write(device, E1000_RDH, 0);
    e1000_write(device, E1000_RDT, E1000_RECEIVE_DESCRIPTOR_COUNT - 1);
    device->receive_next = 0;
}

/* Transmit descriptors start with DONE set, which marks them free for e1000_send. */
static void e1000_setup_transmit_ring(e1000_device_t *device, uint64_t descriptors_physical, uint64_t buffers_physical) {
    for (int index = 0; index < E1000_TRANSMIT_DESCRIPTOR_COUNT; index++) {
        device->transmit_descriptors[index].buffer_address = buffers_physical + (uint64_t)index * NETWORK_BUFFER_SIZE;
        device->transmit_descriptors[index].status = E1000_DESCRIPTOR_DONE;
    }
    e1000_write(device, E1000_TDBAL, (uint32_t)descriptors_physical);
    e1000_write(device, E1000_TDBAH, (uint32_t)(descriptors_physical >> 32));
    e1000_write(device, E1000_TDLEN, E1000_TRANSMIT_DESCRIPTOR_COUNT * sizeof(struct e1000_transmit_descriptor));
    e1000_write(device, E1000_TDH, 0);
    e1000_write(device, E1000_TDT, 0);
    device->transmit_next = 0;
}

/* Programs the rings and starts receive and transmit; the descriptor memory is laid out from memory_physical. */
static void e1000_enable_rings(e1000_device_t *device) {
    e1000_setup_receive_ring(device, device->memory_physical, device->memory_physical + E1000_DESCRIPTOR_AREA_SIZE);
    e1000_setup_transmit_ring(device, device->memory_physical + E1000_DESCRIPTOR_AREA_SIZE / 2,
                              device->memory_physical + E1000_DESCRIPTOR_AREA_SIZE + E1000_RECEIVE_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE);
    for (int entry = 0; entry < E1000_MTA_ENTRIES; entry++) e1000_write(device, E1000_MTA + entry * 4, 0);
    e1000_write(device, E1000_TIPG, E1000_TIPG_IEEE_COPPER);
    e1000_write(device, E1000_TCTL, E1000_TCTL_EN | E1000_TCTL_PSP | E1000_TCTL_COLLISION_THRESHOLD | E1000_TCTL_COLLISION_DISTANCE);
    e1000_write(device, E1000_RCTL, E1000_RCTL_EN | E1000_RCTL_MPE | E1000_RCTL_BAM | E1000_RCTL_SECRC);
}

/* Linux e1000_flush_tx_ring: one dummy descriptor (it reads the ring memory itself) drains the transmit queue. */
void e1000_flush_transmit_ring(e1000_device_t *device) {
    if (!device->transmit_descriptors) return;
    e1000_write(device, E1000_TCTL, e1000_read(device, E1000_TCTL) | E1000_TCTL_EN);
    volatile struct e1000_transmit_descriptor *descriptor = &device->transmit_descriptors[device->transmit_next];
    descriptor->buffer_address = device->memory_physical;
    descriptor->length = E1000_FLUSH_FRAME_LENGTH;
    descriptor->checksum_offset = 0;
    descriptor->command = E1000_TRANSMIT_COMMAND_IFCS;
    descriptor->status = 0;
    descriptor->checksum_start = 0;
    descriptor->special = 0;
    device->transmit_next = (uint16_t)((device->transmit_next + 1) % E1000_TRANSMIT_DESCRIPTOR_COUNT);
    dma_memory_barrier();
    e1000_write(device, E1000_TDT, device->transmit_next);
    poll_delay_microseconds(E1000_FLUSH_SETTLE_MICROSECONDS);
}

/* Linux e1000_flush_rx_ring: prefetch threshold 31, host threshold 1 in descriptor units, receive enabled for a moment. */
void e1000_flush_receive_ring(e1000_device_t *device) {
    uint32_t receive_control = e1000_read(device, E1000_RCTL) & ~E1000_RCTL_EN;
    e1000_write(device, E1000_RCTL, receive_control);
    poll_delay_microseconds(E1000_FLUSH_SETTLE_MICROSECONDS);
    uint32_t descriptor_control = e1000_read(device, E1000_RXDCTL) & ~E1000_RXDCTL_THRESHOLDS_MASK;
    e1000_write(device, E1000_RXDCTL, descriptor_control | E1000_RXDCTL_FLUSH_THRESHOLDS);
    e1000_write(device, E1000_RCTL, receive_control | E1000_RCTL_EN);
    poll_delay_microseconds(E1000_FLUSH_SETTLE_MICROSECONDS);
    e1000_write(device, E1000_RCTL, receive_control);
}

void e1000_quiesce(e1000_device_t *device) {
    e1000_disable_interrupts(device);
    e1000_write(device, E1000_RCTL, 0);
    e1000_write(device, E1000_TCTL, 0);
}

void e1000_restore(e1000_device_t *device) {
    e1000_write_station_address(device);
    e1000_enable_rings(device);
    e1000_unmask_interrupts(device);
}

int e1000_start(e1000_device_t *device, const char *driver_name) {
    uint8_t mac_address[MAC_ADDRESS_LENGTH];
    if (!e1000_read_mac_address(device, mac_address)) { network_driver_report_failure(driver_name, "no valid MAC address"); return 0; }

    uint32_t receive_buffers_size = E1000_RECEIVE_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE;
    uint32_t transmit_buffers_size = E1000_TRANSMIT_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE;
    uint64_t memory_size = E1000_DESCRIPTOR_AREA_SIZE + receive_buffers_size + transmit_buffers_size;
    dma_buffer_t memory;
    if (!network_dma_allocate(memory_size, DMA_LIMIT_64_BIT, &memory)) {
        network_driver_report_failure(driver_name, "out of DMA memory");
        return 0;
    }
    device->receive_descriptors = (volatile struct e1000_receive_descriptor *)memory.virtual_address;
    device->transmit_descriptors = (volatile struct e1000_transmit_descriptor *)((uint8_t *)memory.virtual_address + E1000_DESCRIPTOR_AREA_SIZE / 2);
    device->receive_buffers = (uint8_t *)memory.virtual_address + E1000_DESCRIPTOR_AREA_SIZE;
    device->transmit_buffers = device->receive_buffers + receive_buffers_size;

    device->memory_physical = memory.physical_address;
    memory_copy(device->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    e1000_enable_rings(device);
    int interrupt_driven = e1000_enable_interrupts(device);
    network_interface_t *interface = network_interface_register(driver_name, mac_address, &e1000_operations, device);
    if (!interface) {
        e1000_quiesce(device);
        pci_detach_interrupt(device->pci_device, e1000_interrupt, device);
        network_dma_free(&memory, memory_size);
        return 0;
    }
    interface->interrupt_driven = interrupt_driven;
    return 1;
}

/* 8254x parts with the classic register set; QEMU emulates 0x100E (default), 0x100F (e1000-82545em) and 0x100C (e1000-82544gc). */
#define E1000_DEVICE(device_id) PCI_DEVICE_ENTRY(PCI_VENDOR_INTEL, device_id)
static const pci_device_id_t e1000_identifiers[] = {
    E1000_DEVICE(0x100C),   /* 82544GC copper */
    E1000_DEVICE(0x100E),   /* 82540EM desktop */
    E1000_DEVICE(0x100F),   /* 82545EM copper */
    E1000_DEVICE(0x1010),   /* 82546EB copper, dual port */
    E1000_DEVICE(0x1015),   /* 82540EM LOM */
    E1000_DEVICE(0x1016),   /* 82540EP LOM */
    E1000_DEVICE(0x1017),   /* 82540EP */
    E1000_DEVICE(0x101E),   /* 82540EP mobile */
    E1000_DEVICE(0x1026),   /* 82545GM copper */
    PCI_TABLE_END,
};

static int e1000_reset(e1000_device_t *device) {
    e1000_disable_interrupts(device);
    e1000_write(device, E1000_CTRL, e1000_read(device, E1000_CTRL) | E1000_CTRL_RST);
    poll_delay_microseconds(10);
    if (!network_wait_for_bits(device->registers, E1000_CTRL, E1000_CTRL_RST, 0, E1000_RESET_TIMEOUT_MICROSECONDS)) return 0;
    e1000_disable_interrupts(device);
    return 1;
}

static int e1000_probe(device_t *device) {
    const pci_device_t *pci_device = pci_device_of(device);
    e1000_device_t *state = kmalloc(sizeof(e1000_device_t));
    if (!state) { network_driver_report_failure("e1000", "out of memory"); return -ENOMEM; }
    memory_set(state, 0, sizeof(*state));
    state->pci_device = pci_device;
    state->registers = network_map_registers(pci_device);
    if (!state->registers) { network_driver_report_failure("e1000", "no register BAR"); kfree(state); return -ENODEV; }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!e1000_reset(state)) { network_driver_report_failure("e1000", "reset timed out"); kfree(state); return -ETIMEDOUT; }
    e1000_set_link_up(state);
    if (!e1000_start(state, "e1000")) { kfree(state); return -EIO; }
    device->driver_data = state;
    return 0;
}

static int e1000_suspend(device_t *device) {
    e1000_quiesce(device->driver_data);
    return 0;
}

static int e1000_resume(device_t *device) {
    e1000_device_t *state = device->driver_data;
    if (!e1000_reset(state)) return -ETIMEDOUT;
    e1000_set_link_up(state);
    e1000_restore(state);
    return 0;
}

static void e1000_shutdown(device_t *device) { e1000_quiesce(device->driver_data); }

static const device_power_operations_t e1000_power = { .suspend = e1000_suspend, .resume = e1000_resume };

static device_driver_t e1000_driver = {
    .name = "e1000", .bus = &pci_bus_type, .identifiers = e1000_identifiers, .probe = e1000_probe, .shutdown = e1000_shutdown, .power = &e1000_power,
};

void e1000_driver_register(void) { driver_register(&e1000_driver); }
