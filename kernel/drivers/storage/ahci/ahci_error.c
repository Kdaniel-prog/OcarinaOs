/* kernel/drivers/storage/ahci/ahci_error.c — AHCI error handling: NCQ log page 10h, COMRESET and one-by-one retries, like Linux ata_eh (see docs/drivers/storage.md). */
#include "ahci_port.h"
#include "hal/platform/serial.h"

typedef struct {
    uint32_t tag;      /* the command the device failed, AHCI_NO_TAG when unknown */
    uint8_t  error;    /* its ATA error register */
} ahci_failure_t;

/* READ LOG EXT page 10h names the failed NCQ command and stops the device's error state (ACS-4 section 9.13). */
static int ahci_ncq_error_log(ahci_port_t *port, ahci_failure_t *failure) {
    ahci_port_log(port, "NCQ error, reading log page 10h");
    ahci_errors_clear(port);
    if (!ahci_engine_run(port->registers)) return 0;
    ahci_command_t command = { .command = ATA_COMMAND_READ_LOG_EXT, .device = AHCI_FIS_DEVICE_LBA, .lba = ATA_LOG_NCQ_COMMAND_ERROR, .count = 1,
                               .buffer_physical_address = ahci_buffer_physical(port), .byte_count = ATA_SECTOR_SIZE };
    const uint8_t *log = ahci_buffer(port);
    if (ahci_internal_execute(port, &command) != AHCI_RESULT_SUCCESS || (log[0] & AHCI_LOG_NO_QUEUED_ERROR)) {
        ahci_port_log(port, "log page 10h unavailable");
        return 0;
    }
    failure->tag = log[0] & AHCI_LOG_TAG_MASK;
    failure->error = log[AHCI_LOG_ERROR_BYTE];
    return 1;
}

/* The failed command of a device error (PxIS.TFES, since a later Set Device Bits FIS may clear PxTFD.ERR): NCQ log, the one plain command, else a link reset. */
static int ahci_failure_find(ahci_port_t *port, uint32_t task_file, int device_error, ahci_failure_t *failure) {
    if (task_file & (AHCI_TASK_FILE_BUSY | AHCI_TASK_FILE_DATA_REQUEST) || !device_error) return 0;
    uint64_t flags = spinlock_acquire_save(&port->lock);
    uint32_t queued = port->active & port->queued_slots, plain = port->active & ~port->queued_slots;
    spinlock_release_restore(&port->lock, flags);
    if (queued) return ahci_ncq_error_log(port, failure);
    if (!plain) return 0;
    failure->tag = (uint32_t)__builtin_ctz(plain);
    failure->error = (uint8_t)(task_file >> AHCI_TASK_FILE_ERROR_SHIFT);
    return 1;
}

/* Each command the error interrupted runs again on its own, non-queued; a media error or a third failure ends it (Linux ata_eh_finish). */
static uint32_t ahci_outstanding_retry(ahci_port_t *port, const ahci_failure_t *failure) {
    uint64_t flags = spinlock_acquire_save(&port->lock);
    uint32_t outstanding = port->active, retried = 0;
    spinlock_release_restore(&port->lock, flags);
    for (; outstanding; outstanding &= outstanding - 1) {
        uint32_t slot = (uint32_t)__builtin_ctz(outstanding);
        block_request_t *request = port->requests[slot];
        int status = port->engine_stuck ? BLOCK_TRANSFER_DEVICE_STUCK : -1;
        int media_error = slot == failure->tag && (failure->error & ATA_ERROR_UNCORRECTABLE);
        if (!port->offline && !media_error && request->attempts < AHCI_ATTEMPTS) {
            ahci_command_t command;
            request->attempts++;
            retried++;
            ahci_command_from_request(port, request, 0, &command);
            ahci_result_t result = ahci_internal_execute(port, &command);
            status = result == AHCI_RESULT_SUCCESS ? 0 : result == AHCI_RESULT_STUCK ? BLOCK_TRANSFER_DEVICE_STUCK : -1;
        }
        flags = spinlock_acquire_save(&port->lock);
        ahci_slot_complete(port, slot, status);
        spinlock_release_restore(&port->lock, flags);
    }
    return retried;
}

static void ahci_error_describe(const ahci_port_t *port, const block_request_t *timed_out, uint32_t task_file) {
    if (timed_out) {
        ahci_port_log(port, "command timed out");
        return;
    }
    serial_puts("[AHCI] port ");
    serial_put_decimal(port->number);
    serial_puts(": device error, status 0x");
    serial_put_hex((uint8_t)task_file, 2);
    serial_puts(" error 0x");
    serial_put_hex((uint8_t)(task_file >> AHCI_TASK_FILE_ERROR_SHIFT), 2);
    serial_puts("\n");
}

/* Whether error handling has work: an error interrupt with commands out, or a timed-out command the port still owns. Port lock held. */
static int ahci_error_pending(const ahci_port_t *port, const block_request_t *timed_out) {
    if (!port->active) return 0;
    if (!timed_out) return port->recovering;
    return port->requests[timed_out->tag] == timed_out && (port->active & (1u << timed_out->tag)) && !block_request_completed(timed_out);
}

/* Linux ata_eh for one port: finished NCQ slots complete, the failed command is found or the link reset, the rest run again. */
void ahci_error_handle(ahci_port_t *port, block_request_t *timed_out) {
    sleep_lock_acquire(&port->error_lock);
    uint64_t flags = spinlock_acquire_save(&port->lock);
    if (!ahci_error_pending(port, timed_out)) {
        if (!timed_out && !port->active) port->recovering = 0;
        ahci_port_dispatch(port);
        spinlock_release_restore(&port->lock, flags);
        sleep_lock_release(&port->error_lock);
        return;
    }
    port->recovering = 1;
    uint32_t running = ahci_read(port->registers, AHCI_PORT_SATA_ACTIVE) | ahci_read(port->registers, AHCI_PORT_COMMAND_ISSUE) | port->unannounced;
    uint32_t task_file = ahci_read(port->registers, AHCI_PORT_TASK_FILE);
    int device_error = (port->interrupt_causes & AHCI_INTERRUPT_TASK_FILE_ERROR) != 0;
    spinlock_release_restore(&port->lock, flags);
    ahci_error_describe(port, timed_out, task_file);
    int stopped = ahci_engine_stop(port->registers);
    flags = spinlock_acquire_save(&port->lock);
    for (uint32_t done = port->active & port->queued_slots & ~running; done; done &= done - 1)
        ahci_slot_complete(port, (uint32_t)__builtin_ctz(done), 0);
    spinlock_release_restore(&port->lock, flags);
    ahci_failure_t failure = { .tag = AHCI_NO_TAG };
    int found = stopped && !timed_out && ahci_failure_find(port, task_file, device_error, &failure);
    ahci_port_restart(port, !found);
    uint32_t retried = ahci_outstanding_retry(port, &failure);
    flags = spinlock_acquire_save(&port->lock);
    port->recovering = 0;
    port->interrupt_causes = 0;
    ahci_port_dispatch(port);
    spinlock_release_restore(&port->lock, flags);
    wait_queue_wake_all(&port->claim_wait_queue);
    ahci_port_log_number(port, retried, port->offline ? " commands retried, port offline" : " commands retried, error handling done");
    sleep_lock_release(&port->error_lock);
}
