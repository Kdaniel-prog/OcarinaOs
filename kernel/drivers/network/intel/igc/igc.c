/* kernel/drivers/network/intel/igc/igc.c — Intel I225/I226 2.5G Ethernet (Linux igc register layout), advanced descriptors, interrupt driven; untested (see docs/drivers/network.md). */
#include "drivers/network/network_driver.h"
#include "net/core/net.h"
#include "net/core/network_interface.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include <stddef.h>

#define IGC_CTRL                   0x00000
#define IGC_STATUS                 0x00008
#define IGC_EECD                   0x00010
#define IGC_CTRL_EXT               0x00018
#define IGC_RCTL                   0x00100
#define IGC_TCTL                   0x00400
#define IGC_ICR                    0x01500
#define IGC_IMS                    0x01508
#define IGC_IMC                    0x0150C
#define IGC_EIMC                   0x01528
#define IGC_MTA                    0x05200
#define IGC_RAL0                   0x05400
#define IGC_RAH0                   0x05404
#define IGC_RECEIVE_QUEUE0         0x0C000
#define IGC_TRANSMIT_QUEUE0        0x0E000
#define IGC_QUEUE_BASE_LOW         0x00
#define IGC_QUEUE_BASE_HIGH        0x04
#define IGC_QUEUE_LENGTH           0x08
#define IGC_RECEIVE_SPLIT_CONTROL  0x0C   /* SRRCTL */
#define IGC_QUEUE_HEAD             0x10
#define IGC_QUEUE_TAIL             0x18
#define IGC_QUEUE_CONTROL          0x28   /* RXDCTL / TXDCTL */

#define IGC_CTRL_GIO_MASTER_DISABLE   (1u << 2)
#define IGC_CTRL_SET_LINK_UP          (1u << 6)
#define IGC_CTRL_DEVICE_RESET         (1u << 29)
#define IGC_STATUS_FULL_DUPLEX        (1u << 0)
#define IGC_STATUS_LINK_UP            (1u << 1)
#define IGC_STATUS_SPEED_100          (1u << 6)
#define IGC_STATUS_SPEED_1000         (1u << 7)
#define IGC_STATUS_GIO_MASTER_ENABLE  (1u << 19)
#define IGC_STATUS_SPEED_2500         (1u << 22)
#define IGC_EECD_AUTO_READ_DONE       (1u << 9)
#define IGC_CTRL_EXT_DRIVER_LOADED    (1u << 28)
#define IGC_RAH_ADDRESS_VALID         (1u << 31)

#define IGC_RCTL_ENABLE               (1u << 1)
#define IGC_RCTL_MULTICAST_PROMISCUOUS (1u << 4)    /* every multicast frame: IPv6 neighbour discovery and MLD */
#define IGC_RCTL_BROADCAST_ACCEPT     (1u << 15)
#define IGC_RCTL_STRIP_CRC            (1u << 26)
#define IGC_TCTL_ENABLE               (1u << 1)
#define IGC_TCTL_PAD_SHORT_PACKETS    (1u << 3)
#define IGC_TCTL_COLLISION_THRESHOLD  (15u << 4)
#define IGC_TCTL_RETRANSMIT_LATE_COLLISION (1u << 24)
#define IGC_SPLIT_ADVANCED_ONE_BUFFER (1u << 25)
#define IGC_SPLIT_BUFFER_SIZE_2048    (NETWORK_BUFFER_SIZE / 1024)
#define IGC_QUEUE_ENABLE              (1u << 25)
#define IGC_RECEIVE_THRESHOLDS        (8u | (8u << 8) | (4u << 16))
#define IGC_TRANSMIT_THRESHOLDS       (8u | (1u << 8))   /* write-back threshold 0: every RS descriptor reports DONE at once */

#define IGC_TRANSMIT_DATA_DESCRIPTOR  (3u << 20)
#define IGC_TRANSMIT_END_OF_PACKET    (1u << 24)
#define IGC_TRANSMIT_INSERT_CRC       (1u << 25)
#define IGC_TRANSMIT_REPORT_STATUS    (1u << 27)
#define IGC_TRANSMIT_EXTENDED         (1u << 29)
#define IGC_TRANSMIT_PAYLOAD_SHIFT    14
#define IGC_DESCRIPTOR_DONE           (1u << 0)
#define IGC_RECEIVE_END_OF_PACKET     (1u << 1)
#define IGC_RECEIVE_ERROR             (1u << 31)

#define IGC_DESCRIPTOR_COUNT          32
#define IGC_MTA_ENTRIES               128
#define IGC_DESCRIPTOR_AREA_SIZE      4096
#define IGC_QUIESCE_MICROSECONDS      10000
#define IGC_TIMEOUT_MICROSECONDS      100000
#define IGC_MEMORY_SIZE               (IGC_DESCRIPTOR_AREA_SIZE + 2 * IGC_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE)
#define IGC_INTERRUPTS_ENABLED        0x000000D5u   /* transmit written back, link change, receive descriptor minimum, overrun, timer */

/* Advanced descriptors: the driver writes the read format, the NIC overwrites it with the write-back format. */
typedef struct __attribute__((packed)) {
    uint64_t buffer_address;
    uint64_t header_address;   /* write-back: status_error at byte 8, length at byte 12 */
} igc_receive_descriptor_t;

typedef struct __attribute__((packed)) {
    uint64_t buffer_address;
    uint32_t command_type_length;
    uint32_t offload_status;   /* write-back: DONE in bit 0 */
} igc_transmit_descriptor_t;

typedef struct {
    const pci_device_t *pci_device;
    volatile uint8_t *registers;
    dma_buffer_t      memory;
    volatile igc_receive_descriptor_t  *receive_descriptors;
    volatile igc_transmit_descriptor_t *transmit_descriptors;
    uint8_t  *receive_buffers;
    uint8_t  *transmit_buffers;
    uint64_t  receive_buffers_physical;
    uint16_t  receive_next;
    uint16_t  transmit_next;
    uint8_t   mac_address[MAC_ADDRESS_LENGTH];
    uint8_t   interrupt_driven;
} igc_device_t;

static uint32_t igc_read(igc_device_t *device, uint32_t offset) { return mmio_read32(device->registers, offset); }
static void igc_write(igc_device_t *device, uint32_t offset, uint32_t value) { mmio_write32(device->registers, offset, value); }

static void igc_give_receive_descriptor(igc_device_t *device, uint16_t index) {
    device->receive_descriptors[index].buffer_address = device->receive_buffers_physical + (uint64_t)index * NETWORK_BUFFER_SIZE;
    device->receive_descriptors[index].header_address = 0;
}

static int igc_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    igc_device_t *device = interface->driver_context;
    uint16_t index = device->transmit_next;
    volatile igc_transmit_descriptor_t *descriptor = &device->transmit_descriptors[index];
    if (!(descriptor->offload_status & IGC_DESCRIPTOR_DONE)) return -1;
    uint16_t padded_length = network_copy_frame(device->transmit_buffers + (uint32_t)index * NETWORK_BUFFER_SIZE, frame, length);
    descriptor->command_type_length = IGC_TRANSMIT_DATA_DESCRIPTOR | IGC_TRANSMIT_EXTENDED | IGC_TRANSMIT_END_OF_PACKET |
                                      IGC_TRANSMIT_INSERT_CRC | IGC_TRANSMIT_REPORT_STATUS | padded_length;
    descriptor->offload_status = (uint32_t)padded_length << IGC_TRANSMIT_PAYLOAD_SHIFT;
    device->transmit_next = (uint16_t)((index + 1) % IGC_DESCRIPTOR_COUNT);
    dma_memory_barrier();
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_TAIL, device->transmit_next);
    return 0;
}

static int igc_poll(network_interface_t *interface, int budget) {
    igc_device_t *device = interface->driver_context;
    int handled = 0;
    while (handled < budget) {
        uint16_t index = device->receive_next;
        volatile uint8_t *write_back = (volatile uint8_t *)&device->receive_descriptors[index];
        uint32_t status = *(volatile uint32_t *)(write_back + 8);
        if (!(status & IGC_DESCRIPTOR_DONE)) break;
        uint16_t length = *(volatile uint16_t *)(write_back + 12);
        if ((status & IGC_RECEIVE_END_OF_PACKET) && !(status & IGC_RECEIVE_ERROR) && length && length <= NETWORK_BUFFER_SIZE)
            network_interface_receive(interface, device->receive_buffers + (uint32_t)index * NETWORK_BUFFER_SIZE, length);
        igc_give_receive_descriptor(device, index);
        dma_memory_barrier();
        igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_TAIL, index);
        device->receive_next = (uint16_t)((index + 1) % IGC_DESCRIPTOR_COUNT);
        handled++;
    }
    return handled;
}

static void igc_read_link(network_interface_t *interface, network_link_t *link) {
    uint32_t status = igc_read(interface->driver_context, IGC_STATUS);
    link->up = (status & IGC_STATUS_LINK_UP) != 0;
    link->full_duplex = (status & IGC_STATUS_FULL_DUPLEX) != 0;
    if (status & IGC_STATUS_SPEED_1000) link->speed_megabits_per_second = (status & IGC_STATUS_SPEED_2500) ? 2500 : 1000;
    else link->speed_megabits_per_second = (status & IGC_STATUS_SPEED_100) ? 100 : 10;
}

/* Receive address 0 is the station address (Linux igc_rar_set: low half first, Address Valid last). */
static void igc_write_station_address(igc_device_t *device) {
    network_mac_registers_t registers = network_mac_registers(device->mac_address);
    igc_write(device, IGC_RAL0, registers.low);
    igc_write(device, IGC_RAH0, registers.high | IGC_RAH_ADDRESS_VALID);
}

static int igc_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    igc_device_t *device = interface->driver_context;
    memory_copy(device->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    igc_write_station_address(device);
    return 0;
}

static const network_driver_operations_t igc_operations = {
    .send = igc_send, .poll = igc_poll, .read_link = igc_read_link, .set_mac_address = igc_set_mac_address,
};

static void igc_disable_interrupts(igc_device_t *device) {
    igc_write(device, IGC_IMC, 0xFFFFFFFFu);
    igc_write(device, IGC_EIMC, 0xFFFFFFFFu);
    igc_read(device, IGC_ICR);
}

static void igc_interrupt(void *context) {
    igc_device_t *device = context;
    uint32_t causes = igc_read(device, IGC_ICR);
    if (!causes) return;
    igc_write(device, IGC_ICR, causes);
    network_request_service();
}

static int igc_reset(igc_device_t *device) {
    igc_disable_interrupts(device);
    igc_write(device, IGC_RCTL, 0);
    igc_write(device, IGC_TCTL, IGC_TCTL_PAD_SHORT_PACKETS);
    poll_delay_microseconds(IGC_QUIESCE_MICROSECONDS);
    igc_write(device, IGC_CTRL, igc_read(device, IGC_CTRL) | IGC_CTRL_GIO_MASTER_DISABLE);
    if (!network_wait_for_bits(device->registers, IGC_STATUS, IGC_STATUS_GIO_MASTER_ENABLE, 0, IGC_TIMEOUT_MICROSECONDS))
        network_driver_report_failure("igc", "bus master did not stop");
    igc_write(device, IGC_CTRL, igc_read(device, IGC_CTRL) | IGC_CTRL_DEVICE_RESET);
    poll_delay_microseconds(IGC_QUIESCE_MICROSECONDS);
    if (!network_wait_for_bits(device->registers, IGC_EECD, IGC_EECD_AUTO_READ_DONE, IGC_EECD_AUTO_READ_DONE, IGC_TIMEOUT_MICROSECONDS))
        return 0;
    igc_disable_interrupts(device);
    return 1;
}

static int igc_allocate_rings(igc_device_t *device) {
    uint32_t buffers_size = IGC_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE;
    dma_buffer_t memory;
    if (!network_dma_allocate(IGC_MEMORY_SIZE, DMA_LIMIT_64_BIT, &memory)) return 0;
    device->memory = memory;
    uint32_t transmit_descriptors_offset = IGC_DESCRIPTOR_AREA_SIZE / 2;
    device->receive_descriptors = (volatile igc_receive_descriptor_t *)memory.virtual_address;
    device->transmit_descriptors = (volatile igc_transmit_descriptor_t *)((uint8_t *)memory.virtual_address + transmit_descriptors_offset);
    device->receive_buffers = (uint8_t *)memory.virtual_address + IGC_DESCRIPTOR_AREA_SIZE;
    device->transmit_buffers = device->receive_buffers + buffers_size;
    device->receive_buffers_physical = memory.physical_address + IGC_DESCRIPTOR_AREA_SIZE;
    return 1;
}

/* Hands every descriptor to the hardware again and programs both queues; also the resume path. */
static int igc_program_rings(igc_device_t *device) {
    uint64_t memory_physical = device->memory.physical_address;
    uint64_t transmit_buffers_physical = device->receive_buffers_physical + (uint64_t)IGC_DESCRIPTOR_COUNT * NETWORK_BUFFER_SIZE;
    for (uint16_t index = 0; index < IGC_DESCRIPTOR_COUNT; index++) {
        igc_give_receive_descriptor(device, index);
        device->transmit_descriptors[index].buffer_address = transmit_buffers_physical + (uint64_t)index * NETWORK_BUFFER_SIZE;
        device->transmit_descriptors[index].offload_status = IGC_DESCRIPTOR_DONE;
    }
    device->receive_next = 0;
    device->transmit_next = 0;

    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_CONTROL, 0);
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_BASE_LOW, (uint32_t)memory_physical);
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_BASE_HIGH, (uint32_t)(memory_physical >> 32));
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_LENGTH, IGC_DESCRIPTOR_COUNT * sizeof(igc_receive_descriptor_t));
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_RECEIVE_SPLIT_CONTROL, IGC_SPLIT_ADVANCED_ONE_BUFFER | IGC_SPLIT_BUFFER_SIZE_2048);
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_HEAD, 0);
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_TAIL, 0);
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_CONTROL, IGC_QUEUE_ENABLE | IGC_RECEIVE_THRESHOLDS);

    uint64_t transmit_descriptors_physical = memory_physical + IGC_DESCRIPTOR_AREA_SIZE / 2;
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_CONTROL, 0);
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_BASE_LOW, (uint32_t)transmit_descriptors_physical);
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_BASE_HIGH, (uint32_t)(transmit_descriptors_physical >> 32));
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_LENGTH, IGC_DESCRIPTOR_COUNT * sizeof(igc_transmit_descriptor_t));
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_HEAD, 0);
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_TAIL, 0);
    igc_write(device, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_CONTROL, IGC_QUEUE_ENABLE | IGC_TRANSMIT_THRESHOLDS);

    return network_wait_for_bits(device->registers, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_CONTROL, IGC_QUEUE_ENABLE, IGC_QUEUE_ENABLE, IGC_TIMEOUT_MICROSECONDS) &&
           network_wait_for_bits(device->registers, IGC_TRANSMIT_QUEUE0 + IGC_QUEUE_CONTROL, IGC_QUEUE_ENABLE, IGC_QUEUE_ENABLE, IGC_TIMEOUT_MICROSECONDS);
}

static void igc_start(igc_device_t *device) {
    for (int entry = 0; entry < IGC_MTA_ENTRIES; entry++) igc_write(device, IGC_MTA + entry * 4, 0);
    dma_memory_barrier();
    igc_write(device, IGC_RECEIVE_QUEUE0 + IGC_QUEUE_TAIL, IGC_DESCRIPTOR_COUNT - 1);
    igc_write(device, IGC_TCTL, IGC_TCTL_ENABLE | IGC_TCTL_PAD_SHORT_PACKETS | IGC_TCTL_COLLISION_THRESHOLD | IGC_TCTL_RETRANSMIT_LATE_COLLISION);
    igc_write(device, IGC_RCTL, IGC_RCTL_ENABLE | IGC_RCTL_MULTICAST_PROMISCUOUS | IGC_RCTL_BROADCAST_ACCEPT | IGC_RCTL_STRIP_CRC);
}

static void igc_release(igc_device_t *device) {
    igc_reset(device);
    pci_detach_interrupt(device->pci_device, igc_interrupt, device);
    if (device->memory.physical_address) network_dma_free(&device->memory, IGC_MEMORY_SIZE);
    kfree(device);
}

/* Tells the firmware the driver owns the NIC, brings the link up and starts both queues. */
static int igc_bring_up(igc_device_t *device) {
    igc_write(device, IGC_CTRL_EXT, igc_read(device, IGC_CTRL_EXT) | IGC_CTRL_EXT_DRIVER_LOADED);
    igc_write(device, IGC_CTRL, igc_read(device, IGC_CTRL) | IGC_CTRL_SET_LINK_UP);
    if (!igc_program_rings(device)) return 0;
    igc_start(device);
    if (device->interrupt_driven) igc_write(device, IGC_IMS, IGC_INTERRUPTS_ENABLED);
    return 1;
}

static int igc_attach(device_t *model_device, igc_device_t *device) {
    if (!igc_reset(device)) { network_driver_report_failure("igc", "NVM auto-read did not complete after reset"); return -ETIMEDOUT; }
    uint32_t address_low = igc_read(device, IGC_RAL0);
    uint32_t address_high = igc_read(device, IGC_RAH0);
    if (!(address_high & IGC_RAH_ADDRESS_VALID)) { network_driver_report_failure("igc", "no valid MAC address"); return -ENODEV; }
    for (int byte_index = 0; byte_index < 4; byte_index++) device->mac_address[byte_index] = (uint8_t)(address_low >> (8 * byte_index));
    device->mac_address[4] = (uint8_t)address_high;
    device->mac_address[5] = (uint8_t)(address_high >> 8);
    if (!igc_allocate_rings(device)) { network_driver_report_failure("igc", "queue setup failed"); return -ENOMEM; }
    device->interrupt_driven = pci_attach_interrupt_without_msix(device->pci_device, igc_interrupt, device) != PCI_INTERRUPT_NONE;
    if (!igc_bring_up(device)) { network_driver_report_failure("igc", "queue setup failed"); return -EIO; }
    network_interface_t *interface = network_interface_register("igc", device->mac_address, &igc_operations, device);
    if (!interface) return -ENOMEM;
    interface->interrupt_driven = device->interrupt_driven;
    model_device->driver_data = device;
    return 0;
}

#define IGC_DEVICE(device_id) PCI_DEVICE_ENTRY(PCI_VENDOR_INTEL, device_id)
static const pci_device_id_t igc_identifiers[] = {
    /* I225-LM, -V, -I, -IT, -K, -K2, -LMvP */
    IGC_DEVICE(0x15F2), IGC_DEVICE(0x15F3), IGC_DEVICE(0x15F8), IGC_DEVICE(0x0D9F), IGC_DEVICE(0x3100), IGC_DEVICE(0x3101),
    IGC_DEVICE(0x5502),
    /* I226-LM, -V, -IT, -K, -LMvP */
    IGC_DEVICE(0x125B), IGC_DEVICE(0x125C), IGC_DEVICE(0x125D), IGC_DEVICE(0x3102), IGC_DEVICE(0x5503),
    PCI_TABLE_END,
};

static int igc_probe(device_t *device) {
    const pci_device_t *pci_device = pci_device_of(device);
    igc_device_t *state = kmalloc(sizeof(igc_device_t));
    if (!state) { network_driver_report_failure("igc", "out of memory"); return -ENOMEM; }
    memory_zero(state, sizeof(igc_device_t));
    state->pci_device = pci_device;
    state->registers = network_map_registers(pci_device);
    if (!state->registers) { network_driver_report_failure("igc", "no register BAR"); kfree(state); return -ENODEV; }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    int result = igc_attach(device, state);
    if (result < 0) igc_release(state);
    return result;
}

/* A reset stops both queues and the interrupts; the descriptor memory stays allocated. */
static int igc_suspend(device_t *device) {
    return igc_reset(device->driver_data) ? 0 : -ETIMEDOUT;
}

static int igc_resume(device_t *device) {
    igc_device_t *state = device->driver_data;
    if (!igc_reset(state)) return -ETIMEDOUT;
    igc_write_station_address(state);
    return igc_bring_up(state) ? 0 : -EIO;
}

static void igc_shutdown(device_t *device) { igc_reset(device->driver_data); }

static const device_power_operations_t igc_power = { .suspend = igc_suspend, .resume = igc_resume };

static device_driver_t igc_driver = {
    .name = "igc", .bus = &pci_bus_type, .identifiers = igc_identifiers, .probe = igc_probe, .shutdown = igc_shutdown, .power = &igc_power,
};

void igc_driver_register(void) { driver_register(&igc_driver); }
