/* kernel/drivers/storage/ahci/ahci.c — AHCI SATA driver: HBA reset, port start, interrupt-driven READ/WRITE DMA EXT (see docs/drivers/storage.md). */
#include "ahci.h"
#include "drivers/storage/ata/ata.h"
#include "block/block.h"
#include "hal/bus/pci.h"
#include "hal/cpu/poll.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/physical/dma.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "sched/sched.h"
#include <stddef.h>

#define AHCI_PCI_CLASS_STORAGE        0x01
#define AHCI_PCI_SUBCLASS_SATA        0x06
#define AHCI_PCI_INTERFACE_AHCI       0x01
#define AHCI_ABAR_INDEX               5

#define AHCI_HBA_CAPABILITIES         0x00
#define AHCI_HBA_GLOBAL_CONTROL       0x04
#define AHCI_HBA_INTERRUPT_STATUS     0x08
#define AHCI_HBA_PORTS_IMPLEMENTED    0x0C
#define AHCI_HBA_CAPABILITIES_2       0x24
#define AHCI_HBA_HANDOFF_CONTROL      0x28

#define AHCI_GLOBAL_CONTROL_RESET     (1u << 0)
#define AHCI_GLOBAL_CONTROL_INTERRUPT_ENABLE (1u << 1)
#define AHCI_GLOBAL_CONTROL_ENABLE    (1u << 31)
#define AHCI_CAPABILITIES_64_BIT      (1u << 31)    /* CAP.S64A: 64-bit DMA addresses */
#define AHCI_CAPABILITIES_2_HANDOFF   (1u << 0)
#define AHCI_HANDOFF_BIOS_OWNED       (1u << 0)
#define AHCI_HANDOFF_OS_OWNED         (1u << 1)

#define AHCI_PORT_REGISTERS_BASE      0x100
#define AHCI_PORT_REGISTERS_SIZE      0x80
#define AHCI_PORT_COMMAND_LIST_LOW    0x00
#define AHCI_PORT_COMMAND_LIST_HIGH   0x04
#define AHCI_PORT_FIS_LOW             0x08
#define AHCI_PORT_FIS_HIGH            0x0C
#define AHCI_PORT_INTERRUPT_STATUS    0x10
#define AHCI_PORT_INTERRUPT_ENABLE    0x14
#define AHCI_PORT_COMMAND             0x18
#define AHCI_PORT_TASK_FILE           0x20
#define AHCI_PORT_SIGNATURE           0x24
#define AHCI_PORT_SATA_STATUS         0x28
#define AHCI_PORT_SATA_CONTROL        0x2C
#define AHCI_PORT_SATA_ERROR          0x30
#define AHCI_PORT_COMMAND_ISSUE       0x38

#define AHCI_PORT_COMMAND_START             (1u << 0)
#define AHCI_PORT_COMMAND_SPIN_UP           (1u << 1)
#define AHCI_PORT_COMMAND_POWER_ON          (1u << 2)
#define AHCI_PORT_COMMAND_FIS_RECEIVE       (1u << 4)
#define AHCI_PORT_COMMAND_FIS_RUNNING       (1u << 14)
#define AHCI_PORT_COMMAND_LIST_RUNNING      (1u << 15)
#define AHCI_PORT_INTERRUPT_TASK_FILE_ERROR (1u << 30)
#define AHCI_PORT_INTERRUPTS_ENABLED        0x7800000Fu   /* D2H, PIO setup, DMA setup and set-device-bits FISes, plus the error causes */
#define AHCI_TASK_FILE_BUSY                 0x80
#define AHCI_TASK_FILE_DATA_REQUEST         0x08
#define AHCI_TASK_FILE_ERROR                0x01
#define AHCI_SATA_STATUS_DETECTION_MASK     0x0F
#define AHCI_SATA_DEVICE_PRESENT            0x03
#define AHCI_SATA_CONTROL_DETECTION_MASK    0x0F
#define AHCI_SATA_CONTROL_COMRESET          0x01
#define AHCI_SIGNATURE_ATA                  0x00000101u

#define AHCI_PORT_MAXIMUM             32
#define AHCI_DISK_MAXIMUM             8
#define AHCI_FIS_OFFSET               1024
#define AHCI_COMMAND_TABLE_OFFSET     2048
#define AHCI_IDENTIFY_OFFSET          3072
#define AHCI_TRIM_RANGES              (ATA_SECTOR_SIZE / sizeof(uint64_t))
#define AHCI_TRIM_RANGE_SECTORS       65535ULL   /* the 16-bit length field of one range */
#define AHCI_PORT_MEMORY_BYTES        4096          /* the one DMA page of a port */
#define AHCI_FIS_TYPE_HOST_TO_DEVICE  0x27
#define AHCI_FIS_COMMAND_BIT          0x80
#define AHCI_FIS_DEVICE_LBA           0x40
#define AHCI_FIS_LENGTH_DWORDS        5
#define AHCI_HEADER_WRITE             (1u << 6)
#define AHCI_HEADER_PRDT_COUNT_SHIFT  16

#define AHCI_CONTROLLER_MAXIMUM       2
#define AHCI_RESET_TIMEOUT_MILLISECONDS    1000
#define AHCI_HANDOFF_TIMEOUT_MILLISECONDS  2000
#define AHCI_LINK_TIMEOUT_MILLISECONDS     20
#define AHCI_PORT_TIMEOUT_MILLISECONDS     500
#define AHCI_COMRESET_HOLD_MILLISECONDS    1
#define AHCI_DEVICE_READY_TIMEOUT_MILLISECONDS 2000

typedef struct {
    uint32_t flags_and_prdt_length;
    uint32_t transferred_bytes;
    uint32_t command_table_low;
    uint32_t command_table_high;
    uint32_t reserved[4];
} ahci_command_header_t;

typedef struct {
    uint32_t data_low;
    uint32_t data_high;
    uint32_t reserved;
    uint32_t byte_count_minus_one;
} ahci_prdt_entry_t;

typedef struct {
    uint8_t           command_fis[64];
    uint8_t           atapi_command[16];
    uint8_t           reserved[48];
    ahci_prdt_entry_t prdt[1];
} ahci_command_table_t;

typedef struct {
    volatile uint8_t    *abar;
    uint64_t             dma_limit;            /* DMA_LIMIT_64_BIT with CAP.S64A, else DMA_LIMIT_32_BIT */
    pci_interrupt_mode_t interrupt_mode;
    wait_queue_t         completion_wait_queue;
} ahci_controller_t;

typedef struct {
    ahci_controller_t *controller;
    volatile uint8_t  *registers;              /* this port's register block inside the ABAR */
    dma_buffer_t       memory;                 /* command list, received FIS, one command table and the IDENTIFY buffer */
    volatile uint32_t  interrupt_status;       /* port interrupt causes collected by ahci_interrupt */
    int                failed;                 /* recovery failed: every later command fails at once */
} ahci_port_t;

static ahci_controller_t ahci_controllers[AHCI_CONTROLLER_MAXIMUM];
static int ahci_controllers_used = 0;
static ahci_port_t ahci_ports[AHCI_DISK_MAXIMUM];
static int ahci_ports_used = 0;

static uint32_t ahci_read(volatile uint8_t *base, uint32_t offset) { return *(volatile uint32_t *)(base + offset); }
static void ahci_write(volatile uint8_t *base, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(base + offset) = value; }

static int ahci_port_idle(volatile uint8_t *port) {
    return !(ahci_read(port, AHCI_PORT_TASK_FILE) & (AHCI_TASK_FILE_BUSY | AHCI_TASK_FILE_DATA_REQUEST));
}

/* Acknowledges every port the HBA flags, keeping the causes for the waiter, then clears the HBA status. */
static void ahci_interrupt(void *context) {
    ahci_controller_t *controller = context;
    uint32_t pending_ports = ahci_read(controller->abar, AHCI_HBA_INTERRUPT_STATUS);
    if (!pending_ports) return;
    for (int port_number = 0; port_number < AHCI_PORT_MAXIMUM; port_number++) {
        if (!(pending_ports & (1u << port_number))) continue;
        volatile uint8_t *registers = controller->abar + AHCI_PORT_REGISTERS_BASE + port_number * AHCI_PORT_REGISTERS_SIZE;
        uint32_t causes = ahci_read(registers, AHCI_PORT_INTERRUPT_STATUS);
        ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, causes);
        for (int index = 0; index < ahci_ports_used; index++)
            if (ahci_ports[index].registers == registers) ahci_ports[index].interrupt_status |= causes;
    }
    ahci_write(controller->abar, AHCI_HBA_INTERRUPT_STATUS, pending_ports);
    wait_queue_wake_all(&controller->completion_wait_queue);
}

static int ahci_command_finished(void *context) {
    ahci_port_t *port = context;
    return !(ahci_read(port->registers, AHCI_PORT_COMMAND_ISSUE) & 1) ||
           ((port->interrupt_status | ahci_read(port->registers, AHCI_PORT_INTERRUPT_STATUS)) & AHCI_PORT_INTERRUPT_TASK_FILE_ERROR);
}

static int ahci_engine_stop(volatile uint8_t *port) {
    ahci_write(port, AHCI_PORT_COMMAND, ahci_read(port, AHCI_PORT_COMMAND) & ~AHCI_PORT_COMMAND_START);
    return SLEEP_UNTIL(!(ahci_read(port, AHCI_PORT_COMMAND) & AHCI_PORT_COMMAND_LIST_RUNNING), AHCI_PORT_TIMEOUT_MILLISECONDS);
}

/* COMRESET (AHCI 1.3.1 section 10.4.2): DET=1 for at least 1 ms, DET=0, then wait for the link and the device. */
static int ahci_link_reset(volatile uint8_t *port) {
    uint32_t control = ahci_read(port, AHCI_PORT_SATA_CONTROL) & ~AHCI_SATA_CONTROL_DETECTION_MASK;
    ahci_write(port, AHCI_PORT_SATA_CONTROL, control | AHCI_SATA_CONTROL_COMRESET);
    sched_sleep_until(tick_count + SLEEP_TICKS_FROM_MILLISECONDS(AHCI_COMRESET_HOLD_MILLISECONDS));
    ahci_write(port, AHCI_PORT_SATA_CONTROL, control);
    if (!SLEEP_UNTIL((ahci_read(port, AHCI_PORT_SATA_STATUS) & AHCI_SATA_STATUS_DETECTION_MASK) == AHCI_SATA_DEVICE_PRESENT,
                     AHCI_LINK_TIMEOUT_MILLISECONDS)) return 0;
    ahci_write(port, AHCI_PORT_SATA_ERROR, 0xFFFFFFFFu);
    return SLEEP_UNTIL(ahci_port_idle(port), AHCI_DEVICE_READY_TIMEOUT_MILLISECONDS);
}

/* AHCI 1.3.1 section 6.2.2: once the command list stops the HBA no longer touches the buffer; COMRESET a busy device, restart. */
static int ahci_port_recover(ahci_port_t *port) {
    volatile uint8_t *registers = port->registers;
    serial_puts("[AHCI] command failed or timed out, resetting the port\n");
    if (!ahci_engine_stop(registers)) {
        port->failed = 1;
        return BLOCK_TRANSFER_DEVICE_STUCK;
    }
    ahci_write(registers, AHCI_PORT_SATA_ERROR, 0xFFFFFFFFu);
    ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, 0xFFFFFFFFu);
    port->interrupt_status = 0;
    if (!ahci_port_idle(registers) && !ahci_link_reset(registers)) {
        port->failed = 1;
        return -1;
    }
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_START);
    return -1;
}

static int ahci_command_failed(ahci_port_t *port) {
    return ((port->interrupt_status | ahci_read(port->registers, AHCI_PORT_INTERRUPT_STATUS)) & AHCI_PORT_INTERRUPT_TASK_FILE_ERROR) ||
           (ahci_read(port->registers, AHCI_PORT_TASK_FILE) & AHCI_TASK_FILE_ERROR);
}

typedef struct {
    uint8_t  command, features;
    uint64_t first_sector;
    uint32_t sector_count;
    uint64_t buffer_physical_address;
    uint32_t byte_count;
    int      is_write;
} ahci_request_t;

/* Issues one command in slot 0 with a single PRDT entry and sleeps until the completion interrupt. */
static int ahci_issue(ahci_port_t *port, const ahci_request_t *request) {
    volatile uint8_t *registers = port->registers;
    uint64_t first_sector = request->first_sector, buffer_physical_address = request->buffer_physical_address;
    uint32_t sector_count = request->sector_count, byte_count = request->byte_count;
    int is_write = request->is_write;
    if (port->failed || !SLEEP_UNTIL(ahci_port_idle(registers), AHCI_PORT_TIMEOUT_MILLISECONDS)) return -1;

    ahci_command_header_t *header = (ahci_command_header_t *)port->memory.virtual_address;
    ahci_command_table_t *table = (ahci_command_table_t *)((uint8_t *)port->memory.virtual_address + AHCI_COMMAND_TABLE_OFFSET);
    uint64_t table_physical = port->memory.physical_address + AHCI_COMMAND_TABLE_OFFSET;
    header->flags_and_prdt_length = AHCI_FIS_LENGTH_DWORDS | (is_write ? AHCI_HEADER_WRITE : 0) |
                                    ((byte_count ? 1u : 0u) << AHCI_HEADER_PRDT_COUNT_SHIFT);
    header->transferred_bytes = 0;
    header->command_table_low = (uint32_t)table_physical;
    header->command_table_high = (uint32_t)(table_physical >> 32);

    for (unsigned byte_index = 0; byte_index < sizeof(table->command_fis); byte_index++) table->command_fis[byte_index] = 0;
    uint8_t *fis = table->command_fis;
    fis[0] = AHCI_FIS_TYPE_HOST_TO_DEVICE;
    fis[1] = AHCI_FIS_COMMAND_BIT;
    fis[2] = request->command;
    fis[3] = request->features;
    fis[7] = AHCI_FIS_DEVICE_LBA;
    for (int lba_byte = 0; lba_byte < 3; lba_byte++) {
        fis[4 + lba_byte] = (uint8_t)(first_sector >> (8 * lba_byte));
        fis[8 + lba_byte] = (uint8_t)(first_sector >> (8 * (lba_byte + 3)));
    }
    fis[12] = (uint8_t)sector_count;
    fis[13] = (uint8_t)(sector_count >> 8);
    table->prdt[0].data_low = (uint32_t)buffer_physical_address;
    table->prdt[0].data_high = (uint32_t)(buffer_physical_address >> 32);
    table->prdt[0].reserved = 0;
    table->prdt[0].byte_count_minus_one = byte_count - 1;

    ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, 0xFFFFFFFFu);
    port->interrupt_status = 0;
    dma_memory_barrier();
    ahci_write(registers, AHCI_PORT_COMMAND_ISSUE, 1);
    ahci_controller_t *controller = port->controller;
    if (!block_command_wait(&controller->completion_wait_queue, ahci_command_finished, port,
                            controller->interrupt_mode == PCI_INTERRUPT_NONE) || ahci_command_failed(port))
        return ahci_port_recover(port);
    return 0;
}

static int ahci_transfer(block_device_t *device, uint64_t first_sector, uint32_t sector_count,
                         uint64_t buffer_physical_address, int is_write) {
    ahci_request_t request = { .command = is_write ? ATA_COMMAND_WRITE_DMA_EXT : ATA_COMMAND_READ_DMA_EXT,
                               .first_sector = first_sector, .sector_count = sector_count,
                               .buffer_physical_address = buffer_physical_address,
                               .byte_count = sector_count * device->sector_size, .is_write = is_write };
    return ahci_issue((ahci_port_t *)device->driver_data, &request);
}

static int ahci_read_sectors(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return ahci_transfer(device, first_sector, sector_count, buffer_physical_address, 0);
}

static int ahci_write_sectors(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return ahci_transfer(device, first_sector, sector_count, buffer_physical_address, 1);
}

static int ahci_flush(block_device_t *device) {
    return ahci_issue((ahci_port_t *)device->driver_data, &(ahci_request_t){ .command = ATA_COMMAND_FLUSH_CACHE_EXT });
}

/* DATA SET MANAGEMENT with TRIM: one 512-byte block of 8-byte ranges (48-bit start, 16-bit length), in the IDENTIFY buffer. */
static int ahci_discard(block_device_t *device, uint64_t first_sector, uint64_t sector_count) {
    ahci_port_t *port = (ahci_port_t *)device->driver_data;
    uint64_t *ranges = (uint64_t *)((uint8_t *)port->memory.virtual_address + AHCI_IDENTIFY_OFFSET);
    for (uint32_t index = 0; index < AHCI_TRIM_RANGES; index++) {
        uint64_t length = sector_count < AHCI_TRIM_RANGE_SECTORS ? sector_count : AHCI_TRIM_RANGE_SECTORS;
        ranges[index] = length ? (length << 48) | first_sector : 0;
        first_sector += length;
        sector_count -= length;
    }
    ahci_request_t request = { .command = ATA_COMMAND_DATA_SET_MANAGEMENT, .features = ATA_FEATURE_TRIM, .sector_count = 1,
                               .buffer_physical_address = port->memory.physical_address + AHCI_IDENTIFY_OFFSET,
                               .byte_count = ATA_SECTOR_SIZE, .is_write = 1 };
    return ahci_issue(port, &request);
}

static int ahci_port_stop(volatile uint8_t *port) {
    if (!ahci_engine_stop(port)) return 0;
    ahci_write(port, AHCI_PORT_COMMAND, ahci_read(port, AHCI_PORT_COMMAND) & ~AHCI_PORT_COMMAND_FIS_RECEIVE);
    return SLEEP_UNTIL(!(ahci_read(port, AHCI_PORT_COMMAND) & AHCI_PORT_COMMAND_FIS_RUNNING), AHCI_PORT_TIMEOUT_MILLISECONDS);
}

/* Points the port at its command list and FIS area and enables FIS receive, which makes the signature valid. */
static int ahci_port_attach_memory(ahci_port_t *port) {
    volatile uint8_t *registers = port->registers;
    if (!ahci_port_stop(registers)) return 0;
    uint64_t command_list = port->memory.physical_address;
    uint64_t fis_area = command_list + AHCI_FIS_OFFSET;
    ahci_write(registers, AHCI_PORT_COMMAND_LIST_LOW, (uint32_t)command_list);
    ahci_write(registers, AHCI_PORT_COMMAND_LIST_HIGH, (uint32_t)(command_list >> 32));
    ahci_write(registers, AHCI_PORT_FIS_LOW, (uint32_t)fis_area);
    ahci_write(registers, AHCI_PORT_FIS_HIGH, (uint32_t)(fis_area >> 32));
    ahci_write(registers, AHCI_PORT_SATA_ERROR, 0xFFFFFFFFu);
    ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, 0xFFFFFFFFu);
    ahci_write(registers, AHCI_PORT_INTERRUPT_ENABLE, AHCI_PORT_INTERRUPTS_ENABLED);
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_FIS_RECEIVE);
    return SLEEP_UNTIL(ahci_port_idle(registers), AHCI_PORT_TIMEOUT_MILLISECONDS);
}

static void ahci_port_register_disk(ahci_port_t *port, int port_number) {
    uint64_t identify_physical = port->memory.physical_address + AHCI_IDENTIFY_OFFSET;
    ahci_request_t identify = { .command = ATA_COMMAND_IDENTIFY, .buffer_physical_address = identify_physical, .byte_count = ATA_SECTOR_SIZE };
    if (ahci_issue(port, &identify) != 0) {
        serial_puts("[AHCI] IDENTIFY failed\n");
        return;
    }
    ata_identity_t identity;
    ata_identify_parse((const uint16_t *)((uint8_t *)port->memory.virtual_address + AHCI_IDENTIFY_OFFSET), &identity);
    serial_puts("[AHCI] port ");
    serial_put_decimal((uint64_t)port_number);
    serial_puts(": ");
    serial_puts(identity.model);
    serial_puts("\n");
    block_device_t description = {
        .driver_name = "AHCI",
        .sector_size = identity.sector_size,
        .sector_count = identity.sector_count,
        .read = ahci_read_sectors,
        .write = ahci_write_sectors,
        .flush = ahci_flush,
        .discard = identity.trim_supported ? ahci_discard : NULL,
        .maximum_discard_sectors = (uint64_t)AHCI_TRIM_RANGES * AHCI_TRIM_RANGE_SECTORS,
        .driver_data = port,
    };
    block_device_name_with_letter(description.name, "sd");
    block_model_append(description.model, identity.model, ATA_MODEL_LENGTH);
    block_device_register(&description);
}

static int ahci_port_link_up(volatile uint8_t *registers) {
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_SPIN_UP | AHCI_PORT_COMMAND_POWER_ON);
    return SLEEP_UNTIL((ahci_read(registers, AHCI_PORT_SATA_STATUS) & AHCI_SATA_STATUS_DETECTION_MASK) == AHCI_SATA_DEVICE_PRESENT,
                       AHCI_LINK_TIMEOUT_MILLISECONDS);
}

/* Points the port at its memory and starts the command engine once an ATA device answers with its signature. */
static int ahci_port_engine_start(ahci_port_t *port) {
    volatile uint8_t *registers = port->registers;
    if (!ahci_port_attach_memory(port)) return 0;
    if (ahci_read(registers, AHCI_PORT_SIGNATURE) != AHCI_SIGNATURE_ATA) {
        ahci_write(registers, AHCI_PORT_INTERRUPT_ENABLE, 0);
        ahci_port_stop(registers);
        return 0;
    }
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_START);
    return 1;
}

static void ahci_probe_port(ahci_controller_t *controller, int port_number) {
    volatile uint8_t *abar = controller->abar;
    if (ahci_ports_used >= AHCI_DISK_MAXIMUM) return;
    volatile uint8_t *registers = abar + AHCI_PORT_REGISTERS_BASE + port_number * AHCI_PORT_REGISTERS_SIZE;
    if (!ahci_port_link_up(registers)) return;

    ahci_port_t *port = &ahci_ports[ahci_ports_used];
    port->controller = controller;
    port->registers = registers;
    if (port->memory.virtual_address && port->memory.physical_address + AHCI_PORT_MEMORY_BYTES - 1 > controller->dma_limit) {
        dma_free(port->memory.physical_address, 1);   /* left by a failed probe of a 64-bit controller */
        port->memory = (dma_buffer_t){ 0 };
    }
    if (!port->memory.virtual_address && !dma_allocate(1, controller->dma_limit, &port->memory)) return;
    if (!ahci_port_engine_start(port)) return;
    ahci_ports_used++;
    ahci_port_register_disk(port, port_number);
}

/* Takes the HBA from the firmware, then resets it so every port starts from a known state. */
static int ahci_reset_controller(volatile uint8_t *abar) {
    if (ahci_read(abar, AHCI_HBA_CAPABILITIES_2) & AHCI_CAPABILITIES_2_HANDOFF) {
        ahci_write(abar, AHCI_HBA_HANDOFF_CONTROL, ahci_read(abar, AHCI_HBA_HANDOFF_CONTROL) | AHCI_HANDOFF_OS_OWNED);
        SLEEP_UNTIL(!(ahci_read(abar, AHCI_HBA_HANDOFF_CONTROL) & AHCI_HANDOFF_BIOS_OWNED), AHCI_HANDOFF_TIMEOUT_MILLISECONDS);
    }
    ahci_write(abar, AHCI_HBA_GLOBAL_CONTROL, AHCI_GLOBAL_CONTROL_ENABLE);
    ahci_write(abar, AHCI_HBA_GLOBAL_CONTROL, AHCI_GLOBAL_CONTROL_ENABLE | AHCI_GLOBAL_CONTROL_RESET);
    if (!SLEEP_UNTIL(!(ahci_read(abar, AHCI_HBA_GLOBAL_CONTROL) & AHCI_GLOBAL_CONTROL_RESET), AHCI_RESET_TIMEOUT_MILLISECONDS)) return 0;
    ahci_write(abar, AHCI_HBA_GLOBAL_CONTROL, AHCI_GLOBAL_CONTROL_ENABLE);
    ahci_write(abar, AHCI_HBA_INTERRUPT_STATUS, 0xFFFFFFFFu);
    ahci_write(abar, AHCI_HBA_GLOBAL_CONTROL, AHCI_GLOBAL_CONTROL_ENABLE | AHCI_GLOBAL_CONTROL_INTERRUPT_ENABLE);
    return 1;
}

static int ahci_initialize_controller(device_t *model_device) {
    const pci_device_t *device = pci_device_of(model_device);
    pci_bar_t abar_location;
    if (ahci_controllers_used >= AHCI_CONTROLLER_MAXIMUM) return -ENOSPC;
    if (!pci_read_bar(device, AHCI_ABAR_INDEX, &abar_location) || abar_location.is_io_space) return -ENODEV;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    ahci_controller_t *controller = &ahci_controllers[ahci_controllers_used];
    volatile uint8_t *abar = (volatile uint8_t *)vmm_map_mmio(abar_location.address, abar_location.size);
    if (!abar) return -ENOMEM;
    uint64_t dma_limit = (ahci_read(abar, AHCI_HBA_CAPABILITIES) & AHCI_CAPABILITIES_64_BIT) ? DMA_LIMIT_64_BIT : DMA_LIMIT_32_BIT;
    *controller = (ahci_controller_t){ .abar = abar, .dma_limit = dma_limit };
    if (!ahci_reset_controller(abar)) {
        serial_puts("[AHCI] HBA reset timed out\n");
        return -ETIMEDOUT;
    }
    ahci_controllers_used++;
    controller->interrupt_mode = pci_attach_interrupt(device, ahci_interrupt, controller);
    uint32_t ports_implemented = ahci_read(abar, AHCI_HBA_PORTS_IMPLEMENTED);
    serial_puts("[AHCI] controller ready, ports implemented=0x");
    serial_put_hex(ports_implemented, 8);
    serial_puts("\n");
    for (int port_number = 0; port_number < AHCI_PORT_MAXIMUM; port_number++)
        if (ports_implemented & (1u << port_number)) ahci_probe_port(controller, port_number);
    model_device->driver_data = controller;
    return 0;
}

/* Stops every command engine and masks the controller's interrupts (suspend and shutdown). */
static void ahci_quiesce(device_t *device) {
    ahci_controller_t *controller = device->driver_data;
    for (int index = 0; index < ahci_ports_used; index++)
        if (ahci_ports[index].controller == controller && !ahci_port_stop(ahci_ports[index].registers))
            serial_puts("[AHCI] a port did not stop\n");
    ahci_write(controller->abar, AHCI_HBA_GLOBAL_CONTROL, AHCI_GLOBAL_CONTROL_ENABLE);
}

static int ahci_suspend(device_t *device) {
    ahci_quiesce(device);
    return 0;
}

/* The controller lost its state in D3: reset it, then bring every known port back to its disk. */
static int ahci_resume(device_t *device) {
    ahci_controller_t *controller = device->driver_data;
    if (!ahci_reset_controller(controller->abar)) return -ETIMEDOUT;
    int result = 0;
    for (int index = 0; index < ahci_ports_used; index++) {
        ahci_port_t *port = &ahci_ports[index];
        if (port->controller == controller && !(ahci_port_link_up(port->registers) && ahci_port_engine_start(port))) result = -EIO;
    }
    return result;
}

static const device_power_operations_t ahci_power = { .suspend = ahci_suspend, .resume = ahci_resume };

static const pci_device_id_t ahci_identifiers[] = {
    PCI_CLASS_INTERFACE_ENTRY(AHCI_PCI_CLASS_STORAGE, AHCI_PCI_SUBCLASS_SATA, AHCI_PCI_INTERFACE_AHCI), PCI_TABLE_END,
};
static device_driver_t ahci_driver = {
    .name = "ahci", .bus = &pci_bus_type, .identifiers = ahci_identifiers, .probe = ahci_initialize_controller, .shutdown = ahci_quiesce, .power = &ahci_power,
};

void ahci_initialize(void) { driver_register(&ahci_driver); }
