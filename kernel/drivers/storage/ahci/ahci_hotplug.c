/* kernel/drivers/storage/ahci/ahci_hotplug.c — AHCI port attach and detach: link up, IDENTIFY, NCQ choice, hot-plug and removal (see docs/drivers/storage.md). */
#include "ahci_port.h"
#include "core/boot_parameters.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"

/* libata.force=[PORT[.DEVICE]:]noncq[,...] with 1-based ATA port numbers (Documentation/admin-guide/kernel-parameters.txt). */
static int ahci_ncq_forced_off(uint32_t ata_port) {
    char value[AHCI_FORCE_TEXT_LENGTH];
    if (boot_parameters_string("libata.force", value, sizeof(value)) != 0) return 0;
    for (const char *entry = value; *entry;) {
        const char *cursor = entry;
        uint32_t port_number = 0;
        int has_port = 0;
        while (*cursor >= '0' && *cursor <= '9') { port_number = port_number * 10 + (uint32_t)(*cursor++ - '0'); has_port = 1; }
        while (*cursor == '.' || (*cursor >= '0' && *cursor <= '9')) cursor++;
        if (has_port && *cursor == ':') cursor++;
        else cursor = entry;
        const char *keyword = "noncq";
        while (*keyword && *cursor == *keyword) { cursor++; keyword++; }
        if (!*keyword && (*cursor == ',' || !*cursor) && (!has_port || port_number == ata_port)) return 1;
        while (*cursor && *cursor != ',') cursor++;
        entry = *cursor ? cursor + 1 : cursor;
    }
    return 0;
}

static void ahci_ncq_choose(ahci_port_t *port, const ata_identity_t *identity) {
    uint32_t depth = identity->ncq_depth < port->controller->slot_count ? identity->ncq_depth : port->controller->slot_count;
    if (!port->controller->ncq_supported || depth < 2) {
        depth = 0;
        ahci_port_log(port, "no NCQ, one command at a time");
    } else if (ahci_ncq_forced_off(port->host_number + 1)) {
        depth = 0;
        ahci_port_log(port, "NCQ turned off by libata.force");
    } else {
        ahci_port_log_number(port, depth, " NCQ slots");
    }
    port->ncq_depth = depth;
    port->queue_limit = depth ? depth : 1;
}

int ahci_port_stop(volatile uint8_t *port) {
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
    ahci_write(registers, AHCI_PORT_SATA_ERROR, AHCI_ALL_BITS);
    ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, AHCI_ALL_BITS);
    ahci_write(registers, AHCI_PORT_INTERRUPT_ENABLE, AHCI_INTERRUPTS_ENABLED);
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_FIS_RECEIVE);
    return SLEEP_UNTIL(ahci_port_idle(registers), AHCI_PORT_TIMEOUT_MILLISECONDS);
}

int ahci_port_link_up(volatile uint8_t *registers) {
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_SPIN_UP | AHCI_PORT_COMMAND_POWER_ON);
    return SLEEP_UNTIL((ahci_read(registers, AHCI_PORT_SATA_STATUS) & AHCI_SATA_STATUS_DETECTION_MASK) == AHCI_SATA_DEVICE_PRESENT,
                       AHCI_LINK_TIMEOUT_MILLISECONDS);
}

/* Points the port at its memory and starts the command engine once an ATA device answers with its signature. */
int ahci_port_engine_start(ahci_port_t *port) {
    volatile uint8_t *registers = port->registers;
    if (!ahci_port_attach_memory(port)) return 0;
    if (ahci_read(registers, AHCI_PORT_SIGNATURE) != AHCI_SIGNATURE_ATA) {
        ahci_write(registers, AHCI_PORT_INTERRUPT_ENABLE, AHCI_INTERRUPTS_HOTPLUG);
        ahci_port_stop(registers);
        return 0;
    }
    ahci_write(registers, AHCI_PORT_COMMAND, ahci_read(registers, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_START);
    return 1;
}

/* A port without a disk still reports a device that arrives (PCS) or leaves (PRCS). */
void ahci_port_hotplug_enable(ahci_port_t *port) {
    ahci_write(port->registers, AHCI_PORT_SATA_ERROR, AHCI_ALL_BITS);
    ahci_write(port->registers, AHCI_PORT_INTERRUPT_STATUS, AHCI_ALL_BITS);
    ahci_write(port->registers, AHCI_PORT_INTERRUPT_ENABLE, AHCI_INTERRUPTS_HOTPLUG);
}

static void ahci_port_state_reset(ahci_port_t *port) {
    port->active = port->queued_slots = port->unannounced = 0;
    port->pending_head = port->pending_count = 0;
    port->exclusive_owner = AHCI_OWNER_NONE;
    port->recovering = 0;
    port->engine_stuck = 0;
    port->interrupt_causes = 0;
    port->ncq_logged = 0;
}

/* Brings up the link, reads IDENTIFY and registers the disk; memory is allocated on the first device and kept. */
void ahci_port_attach(ahci_port_t *port) {
    if (port->disk || !ahci_port_link_up(port->registers)) return;
    if (!port->memory.virtual_address && !dma_allocate(AHCI_PORT_MEMORY_PAGES, port->controller->dma_limit, &port->memory)) return;
    ahci_port_state_reset(port);
    if (!ahci_port_engine_start(port)) return;
    sleep_lock_acquire(&port->error_lock);
    ata_identity_t identity;
    int identified = ahci_identify(port, &identity);
    sleep_lock_release(&port->error_lock);
    if (!identified) {
        ahci_port_log(port, "IDENTIFY failed");
        return;
    }
    ahci_port_log(port, identity.model);
    memory_copy(port->serial, identity.serial, sizeof(port->serial));
    port->sector_size = identity.sector_size;
    ahci_ncq_choose(port, &identity);
    ahci_disk_register(port, &identity);
}

/* Fails every request the port holds; with the engine stopped the HBA no longer touches their buffers. Port lock held. */
static void ahci_port_fail_all(ahci_port_t *port, int stopped) {
    for (; port->pending_count; port->pending_count--) {
        uint32_t tag = port->pending[port->pending_head];
        port->pending_head = (port->pending_head + 1) % AHCI_SLOT_MAXIMUM;
        block_request_t *request = port->requests[tag];
        port->requests[tag] = NULL;
        block_request_complete(request, -1);
    }
    for (uint32_t active = port->active; active; active &= active - 1)
        ahci_slot_complete(port, (uint32_t)__builtin_ctz(active), stopped ? -1 : BLOCK_TRANSFER_DEVICE_STUCK);
}

/* Hot-unplug or delete: requests fail with EIO, the disk and its partitions leave (block_device_unregister), then the SCSI device. */
static void ahci_port_detach(ahci_port_t *port, const char *reason) {
    block_device_t *disk = port->disk;
    if (!disk) return;
    serial_puts("[AHCI] port ");
    serial_put_decimal(port->number);
    serial_puts(": ");
    serial_puts(reason);
    serial_puts(", removing ");
    serial_puts(disk->name);
    serial_puts("\n");
    sleep_lock_acquire(&port->error_lock);
    uint64_t flags = spinlock_acquire_save(&port->lock);
    port->offline = 1;
    spinlock_release_restore(&port->lock, flags);
    int stopped = ahci_engine_stop(port->registers);
    flags = spinlock_acquire_save(&port->lock);
    ahci_port_fail_all(port, stopped);
    spinlock_release_restore(&port->lock, flags);
    wait_queue_wake_all(&port->claim_wait_queue);
    sleep_lock_release(&port->error_lock);
    port->disk = NULL;
    block_device_unregister(disk);
    ahci_scsi_device_t *scsi = port->scsi_device;
    port->scsi_device = NULL;
    if (scsi) device_remove(&scsi->device);
}

/* After PhyRdy changed on a port with a disk: the same serial number keeps the disk, another drive replaces it. */
static int ahci_port_same_device(ahci_port_t *port) {
    if (!ahci_port_claim(port)) return 0;
    sleep_lock_acquire(&port->error_lock);
    ata_identity_t identity;
    int same = ahci_identify(port, &identity) && memory_equal(identity.serial, port->serial, sizeof(port->serial));
    sleep_lock_release(&port->error_lock);
    ahci_port_unclaim(port);
    return same;
}

static void ahci_port_hotplug(ahci_port_t *port) {
    if (!ahci_port_link_up(port->registers)) {
        ahci_port_detach(port, "device unplugged");
        return;
    }
    if (!port->disk) {
        ahci_port_log(port, "device plugged in");
        ahci_port_attach(port);
        return;
    }
    if (ahci_port_same_device(port)) return;
    ahci_port_detach(port, "device replaced");
    ahci_port_attach(port);
}

void ahci_port_events_handle(ahci_port_t *port) {
    uint32_t events = __atomic_exchange_n(&port->events, 0, __ATOMIC_ACQ_REL);
    if (events & AHCI_EVENT_ERROR) ahci_error_handle(port, NULL);
    if (events & AHCI_EVENT_DELETE) ahci_port_detach(port, "deleted through sysfs");
    if (events & AHCI_EVENT_HOTPLUG) ahci_port_hotplug(port);
    if (events & AHCI_EVENT_SCAN) ahci_port_attach(port);
}
