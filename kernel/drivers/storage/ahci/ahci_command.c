/* kernel/drivers/storage/ahci/ahci_command.c — AHCI command slots: NCQ issue and completion, internal commands, engine and COMRESET (see docs/drivers/storage.md). */
#include "ahci_port.h"
#include "lib/bit_count.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"

void ahci_port_log(const ahci_port_t *port, const char *text) {
    serial_puts("[AHCI] port ");
    serial_put_decimal(port->number);
    serial_puts(": ");
    serial_puts(text);
    serial_puts("\n");
}

void ahci_port_log_number(const ahci_port_t *port, uint64_t number, const char *text) {
    serial_puts("[AHCI] port ");
    serial_put_decimal(port->number);
    serial_puts(": ");
    serial_put_decimal(number);
    serial_puts(text);
    serial_puts("\n");
}

static void ahci_slot_prepare(ahci_port_t *port, uint32_t slot, const ahci_command_t *command) {
    ahci_command_header_t *header = (ahci_command_header_t *)port->memory.virtual_address + slot;
    uint32_t table_offset = AHCI_COMMAND_TABLE_OFFSET + slot * AHCI_COMMAND_TABLE_STRIDE;
    ahci_command_table_t *table = (ahci_command_table_t *)((uint8_t *)port->memory.virtual_address + table_offset);
    uint64_t table_physical = port->memory.physical_address + table_offset;
    header->flags_and_prdt_length = AHCI_FIS_LENGTH_DWORDS | (command->is_write ? AHCI_HEADER_WRITE : 0) |
                                    ((command->byte_count ? 1u : 0u) << AHCI_HEADER_PRDT_COUNT_SHIFT);
    header->transferred_bytes = 0;
    header->command_table_low = (uint32_t)table_physical;
    header->command_table_high = (uint32_t)(table_physical >> 32);

    uint8_t *fis = table->command_fis;
    memory_zero(fis, sizeof(table->command_fis));
    fis[0] = AHCI_FIS_TYPE_HOST_TO_DEVICE;
    fis[1] = AHCI_FIS_COMMAND_BIT;
    fis[2] = command->command;
    fis[3] = (uint8_t)command->features;
    fis[7] = command->device;
    for (int lba_byte = 0; lba_byte < 3; lba_byte++) {
        fis[4 + lba_byte] = (uint8_t)(command->lba >> (8 * lba_byte));
        fis[8 + lba_byte] = (uint8_t)(command->lba >> (8 * (lba_byte + 3)));
    }
    fis[11] = (uint8_t)(command->features >> 8);
    fis[12] = (uint8_t)command->count;
    fis[13] = (uint8_t)(command->count >> 8);
    table->prdt[0] = (ahci_prdt_entry_t){ .data_low = (uint32_t)command->buffer_physical_address,
                                          .data_high = (uint32_t)(command->buffer_physical_address >> 32),
                                          .byte_count_minus_one = command->byte_count - 1 };
}

/* DATA SET MANAGEMENT with TRIM: one 512-byte block of 8-byte ranges (48-bit start, 16-bit length) in the port's data page. */
static void ahci_trim_ranges_fill(ahci_port_t *port, uint64_t first_sector, uint64_t sector_count) {
    uint64_t *ranges = (uint64_t *)ahci_buffer(port);
    for (uint32_t index = 0; index < AHCI_TRIM_RANGES; index++) {
        uint64_t length = sector_count < AHCI_TRIM_RANGE_SECTORS ? sector_count : AHCI_TRIM_RANGE_SECTORS;
        ranges[index] = length ? (length << 48) | first_sector : 0;
        first_sector += length;
        sector_count -= length;
    }
}

/* READ/WRITE FPDMA QUEUED carry the sector count in the features field and the tag in the count field (SATA 3.3 section 13.6). */
void ahci_command_from_request(ahci_port_t *port, const block_request_t *request, int queued, ahci_command_t *command) {
    *command = (ahci_command_t){ .device = AHCI_FIS_DEVICE_LBA, .lba = request->first_sector,
                                 .buffer_physical_address = request->buffer_physical_address };
    uint16_t sector_count = (uint16_t)request->sector_count;
    int is_write = request->operation == BLOCK_OPERATION_WRITE;
    switch (request->operation) {
    case BLOCK_OPERATION_READ:
    case BLOCK_OPERATION_WRITE:
        command->is_write = (uint8_t)is_write;
        command->byte_count = sector_count * port->sector_size;
        if (queued) {
            command->command = is_write ? ATA_COMMAND_WRITE_FPDMA_QUEUED : ATA_COMMAND_READ_FPDMA_QUEUED;
            command->features = sector_count;
            command->count = (uint16_t)(request->tag << AHCI_NCQ_TAG_SHIFT);
        } else {
            command->command = is_write ? ATA_COMMAND_WRITE_DMA_EXT : ATA_COMMAND_READ_DMA_EXT;
            command->count = sector_count;
        }
        break;
    case BLOCK_OPERATION_FLUSH:
        command->command = ATA_COMMAND_FLUSH_CACHE_EXT;
        command->lba = 0;
        break;
    case BLOCK_OPERATION_DISCARD:
        ahci_trim_ranges_fill(port, request->first_sector, request->sector_count);
        *command = (ahci_command_t){ .command = ATA_COMMAND_DATA_SET_MANAGEMENT, .device = AHCI_FIS_DEVICE_LBA, .features = ATA_FEATURE_TRIM,
                                     .count = 1, .is_write = 1, .buffer_physical_address = ahci_buffer_physical(port),
                                     .byte_count = ATA_SECTOR_SIZE };
        break;
    }
}

static int ahci_request_queued(const ahci_port_t *port, const block_request_t *request) {
    return port->queue_limit > 1 && (request->operation == BLOCK_OPERATION_READ || request->operation == BLOCK_OPERATION_WRITE);
}

/* Hands a slot to the HBA: PxSACT before PxCI for NCQ (AHCI 1.3.1 section 5.6.4.1); io-timeout-fail leaves it unannounced. */
static void ahci_slot_issue(ahci_port_t *port, block_request_t *request, int queued) {
    uint32_t slot = request->tag, bit = 1u << slot;
    ahci_command_t command;
    ahci_command_from_request(port, request, queued, &command);
    ahci_slot_prepare(port, slot, &command);
    port->active |= bit;
    port->issue_sequence[slot] = ++port->next_sequence;
    if (queued) port->queued_slots |= bit;
    else port->exclusive_owner = AHCI_OWNER_REQUEST;
    if (request->fault_injected) {
        port->unannounced |= bit;
        return;
    }
    dma_memory_barrier();
    if (queued) ahci_write(port->registers, AHCI_PORT_SATA_ACTIVE, bit);
    ahci_write(port->registers, AHCI_PORT_COMMAND_ISSUE, bit);
}

/* Starts waiting requests in arrival order; a non-queued one waits for an idle port and holds back the rest. Port lock held. */
void ahci_port_dispatch(ahci_port_t *port) {
    while (port->pending_count && !port->recovering && !port->offline && port->exclusive_owner == AHCI_OWNER_NONE && !port->internal_waiting) {
        block_request_t *request = port->requests[port->pending[port->pending_head]];
        int queued = ahci_request_queued(port, request);
        if (queued ? bit_count(port->queued_slots) >= port->queue_limit : port->active != 0) return;
        port->pending_head = (port->pending_head + 1) % AHCI_SLOT_MAXIMUM;
        port->pending_count--;
        ahci_slot_issue(port, request, queued);
    }
}

/* Port lock held. */
void ahci_slot_complete(ahci_port_t *port, uint32_t slot, int status) {
    uint32_t bit = 1u << slot;
    block_request_t *request = port->requests[slot];
    if (!(port->queued_slots & bit) && port->exclusive_owner == AHCI_OWNER_REQUEST) port->exclusive_owner = AHCI_OWNER_NONE;
    port->requests[slot] = NULL;
    port->active &= ~bit;
    port->queued_slots &= ~bit;
    port->unannounced &= ~bit;
    block_request_complete(request, status);
}

static int ahci_sequence_before(uint32_t left, uint32_t right) { return (int32_t)(left - right) < 0; }

/* A slot issued after one still running finished first: the drive reordered its queue. */
static void ahci_out_of_order_check(ahci_port_t *port, uint32_t done) {
    uint32_t running = port->active & ~done;
    if (port->out_of_order_seen || !running) return;
    uint32_t oldest = port->issue_sequence[__builtin_ctz(running)];
    for (running &= running - 1; running; running &= running - 1)
        if (ahci_sequence_before(port->issue_sequence[__builtin_ctz(running)], oldest)) oldest = port->issue_sequence[__builtin_ctz(running)];
    for (; done; done &= done - 1)
        if (ahci_sequence_before(oldest, port->issue_sequence[__builtin_ctz(done)])) port->out_of_order_seen = 1;
}

static int ahci_port_claimable(void *context) {
    ahci_port_t *port = context;
    return port->offline || (!port->active && !port->recovering && port->exclusive_owner == AHCI_OWNER_NONE);
}

/* Ends every slot whose PxSACT and PxCI bits cleared, then starts waiting requests. Port lock held. */
static void ahci_port_reap(ahci_port_t *port) {
    uint32_t running = ahci_read(port->registers, AHCI_PORT_SATA_ACTIVE) | ahci_read(port->registers, AHCI_PORT_COMMAND_ISSUE) | port->unannounced;
    uint32_t done = port->active & ~running;
    if (!done) return;
    ahci_out_of_order_check(port, done);
    for (; done; done &= done - 1) ahci_slot_complete(port, (uint32_t)__builtin_ctz(done), 0);
    ahci_port_dispatch(port);
    if (port->internal_waiting && ahci_port_claimable(port)) wait_queue_wake_all(&port->claim_wait_queue);
}

/* An error stops normal completion until error handling ran; during an internal command only its waiter wakes. */
static void ahci_port_interrupt(ahci_port_t *port, uint32_t causes) {
    if (causes & AHCI_INTERRUPTS_HOTPLUG) {
        ahci_write(port->registers, AHCI_PORT_SATA_ERROR, AHCI_SATA_ERROR_EXCHANGED | AHCI_SATA_ERROR_PHY_READY_CHANGED);
        ahci_event_raise(port, AHCI_EVENT_HOTPLUG);
    }
    uint64_t flags = spinlock_acquire_save(&port->lock);
    port->interrupt_causes |= causes;
    int internal = port->internal_active;
    if (!internal && !port->recovering && port->active) {
        if (causes & AHCI_INTERRUPTS_ERROR) {
            port->recovering = 1;
            ahci_event_raise(port, AHCI_EVENT_ERROR);
        } else {
            ahci_port_reap(port);
        }
    }
    spinlock_release_restore(&port->lock, flags);
    if (internal) wait_queue_wake_all(&port->internal_wait_queue);
}

volatile uint8_t *ahci_port_registers(const ahci_controller_t *controller, uint32_t number) {
    return controller->abar + AHCI_PORT_REGISTERS_BASE + number * AHCI_PORT_REGISTERS_SIZE;
}

/* Acknowledges each port the HBA flags (lowest bit first, so the work grows with the ports that interrupted). */
void ahci_interrupt(void *context) {
    ahci_controller_t *controller = context;
    uint32_t pending_ports = ahci_read(controller->abar, AHCI_HBA_INTERRUPT_STATUS);
    if (!pending_ports) return;
    for (uint32_t ports = pending_ports; ports; ports &= ports - 1) {
        uint32_t number = (uint32_t)__builtin_ctz(ports);
        volatile uint8_t *registers = ahci_port_registers(controller, number);
        uint32_t causes = ahci_read(registers, AHCI_PORT_INTERRUPT_STATUS);
        ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, causes);
        if (controller->ports[number]) ahci_port_interrupt(controller->ports[number], causes);
    }
    ahci_write(controller->abar, AHCI_HBA_INTERRUPT_STATUS, pending_ports);
}

void ahci_port_poll(ahci_port_t *port) {
    uint32_t causes = ahci_read(port->registers, AHCI_PORT_INTERRUPT_STATUS);
    ahci_write(port->registers, AHCI_PORT_INTERRUPT_STATUS, causes);
    ahci_port_interrupt(port, causes);
}

int ahci_engine_stop(volatile uint8_t *port) {
    ahci_write(port, AHCI_PORT_COMMAND, ahci_read(port, AHCI_PORT_COMMAND) & ~AHCI_PORT_COMMAND_START);
    return SLEEP_UNTIL(!(ahci_read(port, AHCI_PORT_COMMAND) & AHCI_PORT_COMMAND_LIST_RUNNING), AHCI_PORT_TIMEOUT_MILLISECONDS);
}

void ahci_errors_clear(ahci_port_t *port) {
    ahci_write(port->registers, AHCI_PORT_SATA_ERROR, AHCI_ALL_BITS);
    ahci_write(port->registers, AHCI_PORT_INTERRUPT_STATUS, AHCI_INTERRUPTS_ERROR);
    port->interrupt_causes = 0;
}

int ahci_engine_run(volatile uint8_t *port) {
    if (ahci_read(port, AHCI_PORT_COMMAND) & AHCI_PORT_COMMAND_START) return 1;
    if (!SLEEP_UNTIL(!(ahci_read(port, AHCI_PORT_COMMAND) & AHCI_PORT_COMMAND_LIST_RUNNING), AHCI_PORT_TIMEOUT_MILLISECONDS)) return 0;
    ahci_write(port, AHCI_PORT_COMMAND, ahci_read(port, AHCI_PORT_COMMAND) | AHCI_PORT_COMMAND_START);
    return 1;
}

/* COMRESET (AHCI 1.3.1 section 10.4.2): DET=1 for at least 1 ms, DET=0, then wait for the link and the device; it also cancels queued commands. */
static int ahci_link_reset(volatile uint8_t *port) {
    uint32_t control = ahci_read(port, AHCI_PORT_SATA_CONTROL) & ~AHCI_SATA_CONTROL_DETECTION_MASK;
    ahci_write(port, AHCI_PORT_SATA_CONTROL, control | AHCI_SATA_CONTROL_COMRESET);
    sched_sleep_until(tick_count + SLEEP_TICKS_FROM_MILLISECONDS(AHCI_COMRESET_HOLD_MILLISECONDS));
    ahci_write(port, AHCI_PORT_SATA_CONTROL, control);
    if (!SLEEP_UNTIL((ahci_read(port, AHCI_PORT_SATA_STATUS) & AHCI_SATA_STATUS_DETECTION_MASK) == AHCI_SATA_DEVICE_PRESENT,
                     AHCI_LINK_TIMEOUT_MILLISECONDS)) return 0;
    ahci_write(port, AHCI_PORT_SATA_ERROR, AHCI_ALL_BITS);
    return SLEEP_UNTIL(ahci_port_idle(port), AHCI_DEVICE_READY_TIMEOUT_MILLISECONDS);
}

/* Error recovery of AHCI 1.3.1 section 6.2.2: stop the list, COMRESET a busy device (or when asked), clear the errors, start again. */
int ahci_port_restart(ahci_port_t *port, int reset) {
    volatile uint8_t *registers = port->registers;
    int stopped = ahci_engine_stop(registers);
    if (!stopped || reset || !ahci_port_idle(registers)) {
        ahci_port_log(port, "COMRESET");
        if (!ahci_link_reset(registers)) {
            port->engine_stuck = !stopped && !ahci_engine_stop(registers);
            port->offline = 1;
            return 0;
        }
        if (!stopped && !ahci_engine_stop(registers)) {
            port->engine_stuck = 1;
            port->offline = 1;
            return 0;
        }
    }
    ahci_errors_clear(port);
    if (ahci_engine_run(registers)) return 1;
    port->offline = 1;
    return 0;
}

static int ahci_internal_finished(void *context) {
    ahci_port_t *port = context;
    return !(ahci_read(port->registers, AHCI_PORT_COMMAND_ISSUE) & (1u << AHCI_INTERNAL_SLOT)) ||
           ((port->interrupt_causes | ahci_read(port->registers, AHCI_PORT_INTERRUPT_STATUS)) & AHCI_INTERRUPTS_ERROR);
}

/* The registers of the last device-to-host register FIS: SMART RETURN STATUS answers in LBA mid and high. */
static void ahci_result_read(const ahci_port_t *port, ahci_command_t *command) {
    uint32_t task_file = ahci_read(port->registers, AHCI_PORT_TASK_FILE);
    const volatile uint8_t *fis = (const volatile uint8_t *)port->memory.virtual_address + AHCI_D2H_FIS_OFFSET;
    command->status = (uint8_t)task_file;
    command->error = (uint8_t)(task_file >> AHCI_TASK_FILE_ERROR_SHIFT);
    command->result_lba = 0;
    for (int lba_byte = 2; lba_byte >= 0; lba_byte--)
        command->result_lba = (command->result_lba << 8) | fis[8 + lba_byte];
    for (int lba_byte = 2; lba_byte >= 0; lba_byte--)
        command->result_lba = (command->result_lba << 8) | fis[4 + lba_byte];
}

/* One non-queued command in slot 0 while the caller owns the idle port (claimed, in error handling or attaching); recovers the port on failure. */
ahci_result_t ahci_internal_execute(ahci_port_t *port, ahci_command_t *command) {
    volatile uint8_t *registers = port->registers;
    if (!SLEEP_UNTIL(ahci_port_idle(registers), AHCI_PORT_TIMEOUT_MILLISECONDS) && !ahci_port_restart(port, 1))
        return port->engine_stuck ? AHCI_RESULT_STUCK : AHCI_RESULT_TIMED_OUT;
    uint64_t flags = spinlock_acquire_save(&port->lock);
    ahci_slot_prepare(port, AHCI_INTERNAL_SLOT, command);
    ahci_write(registers, AHCI_PORT_INTERRUPT_STATUS, AHCI_INTERRUPTS_ERROR);
    port->interrupt_causes = 0;
    port->internal_active = 1;
    dma_memory_barrier();
    ahci_write(registers, AHCI_PORT_COMMAND_ISSUE, 1u << AHCI_INTERNAL_SLOT);
    spinlock_release_restore(&port->lock, flags);
    int finished = block_command_wait(&port->internal_wait_queue, ahci_internal_finished, port, ahci_polled(port));
    flags = spinlock_acquire_save(&port->lock);
    port->internal_active = 0;
    uint32_t causes = port->interrupt_causes | ahci_read(registers, AHCI_PORT_INTERRUPT_STATUS);
    spinlock_release_restore(&port->lock, flags);
    ahci_result_read(port, command);
    if (finished && !(causes & AHCI_INTERRUPTS_ERROR) && !(command->status & AHCI_TASK_FILE_ERROR)) return AHCI_RESULT_SUCCESS;
    if (!ahci_port_restart(port, !finished) && port->engine_stuck) return AHCI_RESULT_STUCK;
    return finished ? AHCI_RESULT_DEVICE_ERROR : AHCI_RESULT_TIMED_OUT;
}

/* Waits until no request owns the port (the FIFO holds back new ones meanwhile); 0 when the port went offline or stayed busy. */
int ahci_port_claim(ahci_port_t *port) {
    uint64_t flags = spinlock_acquire_save(&port->lock);
    port->internal_waiting++;
    spinlock_release_restore(&port->lock, flags);
    int claimed = 0;
    while (!claimed && block_command_wait(&port->claim_wait_queue, ahci_port_claimable, port, ahci_polled(port))) {
        flags = spinlock_acquire_save(&port->lock);
        if (port->offline) {
            spinlock_release_restore(&port->lock, flags);
            break;
        }
        if (ahci_port_claimable(port)) {
            port->exclusive_owner = AHCI_OWNER_INTERNAL;
            claimed = 1;
        }
        spinlock_release_restore(&port->lock, flags);
    }
    flags = spinlock_acquire_save(&port->lock);
    port->internal_waiting--;
    if (!claimed) ahci_port_dispatch(port);
    spinlock_release_restore(&port->lock, flags);
    return claimed;
}

void ahci_port_unclaim(ahci_port_t *port) {
    uint64_t flags = spinlock_acquire_save(&port->lock);
    port->exclusive_owner = AHCI_OWNER_NONE;
    ahci_port_dispatch(port);
    spinlock_release_restore(&port->lock, flags);
    wait_queue_wake_all(&port->claim_wait_queue);
}

int ahci_identify(ahci_port_t *port, ata_identity_t *identity) {
    ahci_command_t command = { .command = ATA_COMMAND_IDENTIFY, .buffer_physical_address = ahci_buffer_physical(port), .byte_count = ATA_SECTOR_SIZE };
    if (ahci_internal_execute(port, &command) != AHCI_RESULT_SUCCESS) return 0;
    ata_identify_parse((const uint16_t *)ahci_buffer(port), identity);
    return 1;
}
