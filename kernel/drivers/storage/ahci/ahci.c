/* kernel/drivers/storage/ahci/ahci.c — AHCI SATA driver: HBA probe, block device callbacks, the service thread and power transitions (see docs/drivers/storage.md). */
#include "ahci.h"
#include "ahci_port.h"
#include "core/kernel_services.h"
#include "compatibility/linux/linux_uapi.h"
#include "lib/bit_count.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"

static ahci_controller_t ahci_controllers[AHCI_CONTROLLER_MAXIMUM];
static int ahci_controllers_used = 0;
static uint32_t ahci_host_count = 0;
static wait_queue_t ahci_service_wait_queue = WAIT_QUEUE_INITIALIZER;
static int ahci_service_started = 0;

/* The service thread handles errors, hot-plug and sysfs requests in thread context; any context may raise one. */
void ahci_event_raise(ahci_port_t *port, uint32_t event) {
    __atomic_or_fetch(&port->events, event, __ATOMIC_RELEASE);
    __atomic_or_fetch(&port->controller->event_ports, 1u << port->number, __ATOMIC_RELEASE);
    wait_queue_wake_all(&ahci_service_wait_queue);
}

/* Logs the first out-of-order completion and each new power of two of NCQ commands in flight: the evidence for the queue. */
static void ahci_queue_note(ahci_port_t *port, uint32_t queued) {
    if (port->out_of_order_seen == 1) {
        port->out_of_order_seen = 2;
        ahci_port_log(port, "NCQ commands completed out of order");
    }
    if (queued < 2 || (queued & (queued - 1)) || queued <= port->ncq_logged) return;
    port->ncq_logged = queued;
    ahci_port_log_number(port, queued, " NCQ commands in flight");
}

/* Never sleeps: a request the port cannot take yet waits in the FIFO, so a lost command still times out for its waiter. */
static void ahci_submit(block_device_t *disk, block_request_t *request) {
    ahci_port_t *port = disk->driver_data;
    request->attempts = 1;
    uint64_t flags = spinlock_acquire_save(&port->lock);
    if (port->offline) {
        spinlock_release_restore(&port->lock, flags);
        block_request_complete(request, -1);
        return;
    }
    port->requests[request->tag] = request;
    port->pending[(port->pending_head + port->pending_count++) % AHCI_SLOT_MAXIMUM] = (uint8_t)request->tag;
    ahci_port_dispatch(port);
    uint32_t queued = bit_count(port->queued_slots);
    spinlock_release_restore(&port->lock, flags);
    if (request->fault_injected) ahci_port_log(port, "io-timeout-fail: a command is not issued");
    ahci_queue_note(port, queued);
}

static void ahci_poll(block_device_t *disk) { ahci_port_poll(disk->driver_data); }

static void ahci_timeout(block_device_t *disk, block_request_t *request) {
    ahci_port_t *port = disk->driver_data;
    ahci_port_poll(port);
    if (block_request_completed(request)) {
        ahci_port_log(port, "a completion arrived without its interrupt");
        return;
    }
    ahci_error_handle(port, request);
}

/* SMART and IDENTIFY for SG_IO and HDIO_DRIVE_CMD: the port drains, the command runs alone, then the queue goes on. */
static int ahci_ata_command(block_device_t *disk, block_ata_taskfile_t *taskfile) {
    ahci_port_t *port = disk->driver_data;
    uint32_t bytes = (uint32_t)taskfile->data_sectors * ATA_SECTOR_SIZE;
    if (bytes > BLOCK_PASSTHROUGH_BYTES_MAXIMUM || !ahci_port_claim(port)) return -1;
    sleep_lock_acquire(&port->error_lock);
    ahci_command_t command = { .command = taskfile->command, .device = taskfile->device, .features = taskfile->features, .count = taskfile->count,
                               .lba = taskfile->lba, .buffer_physical_address = ahci_buffer_physical(port), .byte_count = bytes };
    ahci_result_t result = ahci_internal_execute(port, &command);
    int answered = result == AHCI_RESULT_SUCCESS || result == AHCI_RESULT_DEVICE_ERROR;
    if (answered) {
        if (bytes && result == AHCI_RESULT_SUCCESS) memory_copy(taskfile->buffer, ahci_buffer(port), bytes);
        taskfile->status = command.status;
        taskfile->error = command.error;
        taskfile->lba = command.result_lba;
    }
    sleep_lock_release(&port->error_lock);
    ahci_port_unclaim(port);
    return answered ? 0 : -1;
}

void ahci_disk_register(ahci_port_t *port, const ata_identity_t *identity) {
    ahci_scsi_device_t *scsi = ahci_scsi_device_add(port);
    if (!scsi) return;
    block_device_t description = {
        .driver_name = "AHCI",
        .sector_size = identity->sector_size,
        .sector_count = identity->sector_count,
        .submit = ahci_submit,
        .poll = ahci_poll,
        .timeout = ahci_timeout,
        .queue_depth = port->ncq_depth ? port->ncq_depth : 1,
        .volatile_write_cache = 1,
        .discard_supported = (uint8_t)identity->trim_supported,
        .polled = ahci_polled(port),
        .maximum_discard_sectors = (uint64_t)AHCI_TRIM_RANGES * AHCI_TRIM_RANGE_SECTORS,
        .ata_command = ahci_ata_command,
        .driver_data = port,
    };
    description.device.parent = &scsi->device;
    block_device_name_with_letter(description.name, "sd");
    block_model_append(description.model, identity->model, ATA_MODEL_LENGTH);
    port->offline = 0;
    port->disk = block_device_register(&description);
    if (port->disk) return;
    port->offline = 1;
    port->scsi_device = NULL;
    device_remove(&scsi->device);
}

static int ahci_events_pending(void *context) {
    (void)context;
    for (int index = 0; index < ahci_controllers_used; index++)
        if (ahci_controllers[index].event_ports) return 1;
    return 0;
}

static void ahci_service_thread(void) {
    for (;;) {
        wait_queue_wait(&ahci_service_wait_queue, ahci_events_pending, NULL);
        for (int index = 0; index < ahci_controllers_used; index++) {
            ahci_controller_t *controller = &ahci_controllers[index];
            for (uint32_t ports = __atomic_exchange_n(&controller->event_ports, 0, __ATOMIC_ACQ_REL); ports; ports &= ports - 1)
                ahci_port_events_handle(controller->ports[__builtin_ctz(ports)]);
        }
    }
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
    ahci_write(abar, AHCI_HBA_INTERRUPT_STATUS, AHCI_ALL_BITS);
    ahci_write(abar, AHCI_HBA_GLOBAL_CONTROL, AHCI_GLOBAL_CONTROL_ENABLE | AHCI_GLOBAL_CONTROL_INTERRUPT_ENABLE);
    return 1;
}

/* Every implemented port gets its SCSI host at once, so a disk plugged in later finds it. */
static void ahci_port_create(ahci_controller_t *controller, uint32_t number) {
    ahci_port_t *port = kmalloc(sizeof(*port));
    if (!port) return;
    memory_zero(port, sizeof(*port));   // zero is the unlocked state of every lock and wait queue
    port->controller = controller;
    port->registers = ahci_port_registers(controller, number);
    port->number = number;
    port->host_number = ahci_host_count++;
    port->offline = 1;
    port->queue_limit = 1;
    ahci_host_add(port);
    ahci_port_hotplug_enable(port);
    controller->ports[number] = port;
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
    uint32_t capabilities = ahci_read(abar, AHCI_HBA_CAPABILITIES);
    *controller = (ahci_controller_t){ .abar = abar, .model_device = model_device,
                                       .dma_limit = (capabilities & AHCI_CAPABILITIES_64_BIT) ? DMA_LIMIT_64_BIT : DMA_LIMIT_32_BIT,
                                       .slot_count = ((capabilities >> AHCI_CAPABILITIES_SLOTS_SHIFT) & AHCI_CAPABILITIES_SLOTS_MASK) + 1,
                                       .ncq_supported = (capabilities & AHCI_CAPABILITIES_NCQ) != 0 };
    if (!ahci_reset_controller(abar)) {
        serial_puts("[AHCI] HBA reset timed out\n");
        return -ETIMEDOUT;
    }
    if (!ahci_service_started) ahci_service_started = kernel_thread_start(ahci_service_thread) != NULL;
    ahci_controllers_used++;
    model_device->driver_data = controller;
    controller->interrupt_mode = pci_attach_interrupt(device, ahci_interrupt, controller);
    uint32_t ports_implemented = ahci_read(abar, AHCI_HBA_PORTS_IMPLEMENTED);
    serial_puts("[AHCI] controller ready, ports implemented=0x");
    serial_put_hex(ports_implemented, 8);
    serial_puts("\n");
    for (uint32_t ports = ports_implemented; ports; ports &= ports - 1) ahci_port_create(controller, (uint32_t)__builtin_ctz(ports));
    for (uint32_t ports = ports_implemented; ports; ports &= ports - 1)
        if (controller->ports[__builtin_ctz(ports)]) ahci_port_attach(controller->ports[__builtin_ctz(ports)]);
    return 0;
}

/* Stops every command engine and masks the controller's interrupts; the block layer drained the queues first (block_io_suspend). */
static void ahci_quiesce(device_t *device) {
    ahci_controller_t *controller = device->driver_data;
    for (uint32_t number = 0; number < AHCI_PORT_MAXIMUM; number++) {
        ahci_port_t *port = controller->ports[number];
        if (port && port->disk && !ahci_port_stop(port->registers)) ahci_port_log(port, "did not stop");
    }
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
    for (uint32_t number = 0; number < AHCI_PORT_MAXIMUM; number++) {
        ahci_port_t *port = controller->ports[number];
        if (!port) continue;
        ahci_port_hotplug_enable(port);
        if (port->disk && !(ahci_port_link_up(port->registers) && ahci_port_engine_start(port))) result = -EIO;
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
