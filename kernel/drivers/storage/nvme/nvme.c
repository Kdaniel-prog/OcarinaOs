/* kernel/drivers/storage/nvme/nvme.c — NVMe driver: one interrupt-driven I/O queue pair per CPU, timeout reset and retry, health log pass-through (see docs/drivers/storage.md). */
#include "nvme.h"
#include "block/block.h"
#include "hal/bus/pci.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/poll.h"
#include "lib/bit_count.h"
#include "lib/memory.h"
#include "lib/locks/sleep_lock.h"
#include "mm/physical/dma.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "core/boot_parameters.h"
#include "hal/platform/serial.h"
#include "sched/sched.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define NVME_PCI_CLASS_STORAGE         0x01
#define NVME_PCI_SUBCLASS_NVM          0x08
#define NVME_PCI_INTERFACE_NVME        0x02

#define NVME_REGISTER_CAPABILITIES     0x00
#define NVME_REGISTER_CONFIGURATION    0x14
#define NVME_REGISTER_STATUS           0x1C
#define NVME_REGISTER_ADMIN_ATTRIBUTES 0x24
#define NVME_REGISTER_ADMIN_SUBMISSION 0x28
#define NVME_REGISTER_ADMIN_COMPLETION 0x30
#define NVME_REGISTER_DOORBELLS        0x1000

#define NVME_CAPABILITY_MAXIMUM_QUEUE_MASK   0xFFFFu
#define NVME_CAPABILITY_TIMEOUT_SHIFT        24
#define NVME_CAPABILITY_DOORBELL_STRIDE_SHIFT 32
#define NVME_TIMEOUT_UNIT_MILLISECONDS       500u
#define NVME_CONFIGURATION_ENABLE            (1u << 0)
#define NVME_CONFIGURATION_SUBMISSION_SIZE   (6u << 16)    /* 2^6 = 64-byte submission entries */
#define NVME_CONFIGURATION_COMPLETION_SIZE   (4u << 20)    /* 2^4 = 16-byte completion entries */
#define NVME_STATUS_READY                    (1u << 0)
#define NVME_STATUS_FATAL                    (1u << 1)
#define NVME_CONFIGURATION_SHUTDOWN_MASK     (3u << 14)
#define NVME_CONFIGURATION_SHUTDOWN_NORMAL   (1u << 14)
#define NVME_STATUS_SHUTDOWN_MASK            (3u << 2)
#define NVME_STATUS_SHUTDOWN_COMPLETE        (2u << 2)
#define NVME_SHUTDOWN_TIMEOUT_MILLISECONDS   5000u        /* Linux nvme shutdown_timeout */

#define NVME_ADMIN_GET_LOG_PAGE              0x02
#define NVME_ADMIN_CREATE_SUBMISSION_QUEUE   0x01
#define NVME_ADMIN_CREATE_COMPLETION_QUEUE   0x05
#define NVME_ADMIN_IDENTIFY                  0x06
#define NVME_ADMIN_SET_FEATURES              0x09
#define NVME_ADMIN_GET_FEATURES              0x0A
#define NVME_FEATURE_NUMBER_OF_QUEUES        0x07
#define NVME_IO_FLUSH                        0x00
#define NVME_IO_WRITE                        0x01
#define NVME_IO_READ                         0x02
#define NVME_IO_DATASET_MANAGEMENT           0x09
#define NVME_DATASET_ATTRIBUTE_DEALLOCATE    (1u << 2)
#define NVME_DISCARD_SECTORS_MAXIMUM         0x100000u   /* one range per command: 512 MiB of 512-byte sectors */
#define NVME_IDENTIFY_NAMESPACE              0x00
#define NVME_IDENTIFY_CONTROLLER             0x01
#define NVME_QUEUE_PHYSICALLY_CONTIGUOUS     1u
#define NVME_QUEUE_INTERRUPTS_ENABLED        (1u << 1)
#define NVME_QUEUE_VECTOR_SHIFT              16

#define NVME_CONTROLLER_MODEL_OFFSET         24
#define NVME_CONTROLLER_MODEL_LENGTH         40
#define NVME_CONTROLLER_TRANSFER_SIZE_OFFSET 77
#define NVME_CONTROLLER_NAMESPACES_OFFSET    516
#define NVME_CONTROLLER_WRITE_CACHE_OFFSET   525
#define NVME_CONTROLLER_WRITE_CACHE_PRESENT  0x01
#define NVME_CONTROLLER_ONCS_OFFSET          520
#define NVME_CONTROLLER_ONCS_DATASET_MANAGEMENT (1u << 2)
#define NVME_NAMESPACE_FORMAT_OFFSET         26
#define NVME_NAMESPACE_FORMATS_OFFSET        128
#define NVME_FORMAT_INDEX_MASK               0x0F
#define NVME_FORMAT_SECTOR_SHIFT_BIT         16

#define NVME_PAGE_SIZE                4096u
#define NVME_ADMIN_QUEUE_ENTRIES      16
#define NVME_IO_QUEUE_ENTRIES         32            /* a full queue holds entries - 1 commands, one identifier bit each */
#define NVME_IO_QUEUE_MAXIMUM         16            /* one queue pair per CPU up to this many */
#define NVME_PRP_LIST_BYTES           128           /* per command identifier: the 15 PRP entries of a 64 KiB transfer */
#define NVME_TRANSFER_PAGES_MAXIMUM   16
#define NVME_ADMIN_QUEUE_ID           0
#define NVME_CONTROLLER_MAXIMUM       4
#define NVME_NAMESPACE_MAXIMUM        8
#define NVME_COMPLETION_PHASE         (1u << 16)
#define NVME_COMPLETION_STATUS_SHIFT  17
#define NVME_COMPLETION_IDENTIFIER_MASK 0xFFFFu
#define NVME_STATUS_TIMED_OUT         (-1)
#define NVME_IO_ATTEMPTS              3             /* a command cancelled by a controller reset is issued again twice at most */
#define NVME_SECTOR_SHIFT_MINIMUM     9
#define NVME_SECTOR_SHIFT_MAXIMUM     31
#define NVME_NO_VECTOR                (-1)

typedef struct {
    uint32_t command_dword0;        /* opcode in bits 0-7, command identifier in bits 16-31 */
    uint32_t namespace_id;
    uint64_t reserved;
    uint64_t metadata_pointer;
    uint64_t data_pointer[2];       /* PRP1, PRP2 */
    uint32_t command_specific[6];   /* command dwords 10-15 */
} nvme_submission_entry_t;

typedef struct {
    uint32_t result;
    uint32_t reserved;
    uint32_t submission_head_and_queue;
    uint32_t identifier_phase_status;
} nvme_completion_entry_t;

typedef struct nvme_controller nvme_controller_t;

typedef struct {
    nvme_controller_t *controller;
    uint32_t           id;
    uint32_t           sector_size;
} nvme_namespace_t;

/* One submission and completion queue pair; command identifier n of an I/O queue owns requests[n] and PRP list n. */
typedef struct {
    nvme_controller_t  *controller;
    spinlock_t          lock;               /* tail, head, phase and identifiers, against the interrupt handler */
    dma_buffer_t        submission;
    dma_buffer_t        completion;
    dma_buffer_t        prp_lists;          /* I/O queues only: NVME_PRP_LIST_BYTES per command identifier */
    volatile uint32_t  *submission_doorbell;
    volatile uint32_t  *completion_doorbell;
    uint16_t            id;
    uint16_t            entries;
    uint16_t            submission_tail;
    uint16_t            completion_head;
    uint32_t            expected_phase;
    uint32_t            free_identifiers;   /* bit n: command identifier n is free */
    block_request_t    *requests[NVME_IO_QUEUE_ENTRIES];
    nvme_namespace_t   *namespaces[NVME_IO_QUEUE_ENTRIES];
    int                 vector;             /* its own MSI-X vector, NVME_NO_VECTOR when it shares the controller's */
    uint32_t            cpu;                /* the CPU its interrupt goes to */
    volatile int32_t    interrupt_cpu;      /* the CPU its own vector first ran on, -1 before */
    uint8_t             used;               /* its first command was logged */
    uint8_t             interrupt_logged;
    volatile uint8_t    wrapped;            /* the completion queue went round once: the phase bit flipped */
    uint8_t             wrapped_logged;
} nvme_queue_t;

struct nvme_controller {
    const pci_device_t  *pci_device;
    volatile uint8_t    *registers;
    uint32_t             doorbell_stride;
    uint32_t             timeout_milliseconds;     /* CAP.TO */
    uint32_t             io_queue_entries;
    nvme_queue_t         admin_queue;
    nvme_queue_t        *io_queues;
    uint32_t             io_queue_count;
    uint32_t             namespace_count;          /* namespaces share each queue's identifiers */
    dma_buffer_t         identify_page;            /* admin command data, owned by the admin lock holder */
    char                 model[BLOCK_MODEL_LENGTH];
    pci_interrupt_mode_t interrupt_mode;
    sleep_lock_t         admin_lock;               /* one admin command at a time */
    sleep_lock_t         recovery_lock;            /* one controller reset at a time */
    wait_queue_t         admin_wait_queue;
    wait_queue_t         reset_wait_queue;         /* submitters wait here while a reset runs */
    volatile uint32_t    admin_completed;
    uint16_t             admin_identifier;
    int                  admin_status;
    uint32_t             admin_result;
    volatile uint32_t    resetting;
    volatile uint32_t    reset_generation;         /* counts resets; a request remembers the one it was issued after */
    int                  index;
    uint32_t             maximum_transfer_bytes;
    int                  volatile_write_cache;     /* Identify Controller VWC: Flush is needed for durability */
    int                  discard_supported;        /* Identify Controller ONCS: Dataset Management */
    volatile int         failed;                   /* the reset failed: every later command fails at once */
    int                  shut_down;                /* CC.SHN done at power-off: no command reaches it again */
};

static nvme_controller_t nvme_controllers[NVME_CONTROLLER_MAXIMUM];
static int nvme_controllers_used = 0;
static nvme_namespace_t nvme_namespaces[NVME_NAMESPACE_MAXIMUM];
static int nvme_namespaces_used = 0;

static uint32_t nvme_read32(nvme_controller_t *controller, uint32_t offset) { return *(volatile uint32_t *)(controller->registers + offset); }
static uint64_t nvme_read64(nvme_controller_t *controller, uint32_t offset) {
    return nvme_read32(controller, offset) | ((uint64_t)nvme_read32(controller, offset + 4) << 32);
}
static void nvme_write32(nvme_controller_t *controller, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(controller->registers + offset) = value; }
static void nvme_write64(nvme_controller_t *controller, uint32_t offset, uint64_t value) {
    nvme_write32(controller, offset, (uint32_t)value);
    nvme_write32(controller, offset + 4, (uint32_t)(value >> 32));
}

static uint32_t nvme_all_identifiers(uint32_t count) { return count >= 32 ? 0xFFFFFFFFu : (1u << count) - 1; }

static int nvme_queue_allocate(nvme_queue_t *queue, int with_prp_lists) {
    // nvme_controller_release frees whatever was allocated when this fails halfway.
    return (queue->submission.physical_address || dma_allocate(1, DMA_LIMIT_64_BIT, &queue->submission)) &&
           (queue->completion.physical_address || dma_allocate(1, DMA_LIMIT_64_BIT, &queue->completion)) &&
           (!with_prp_lists || queue->prp_lists.physical_address || dma_allocate(1, DMA_LIMIT_64_BIT, &queue->prp_lists));
}

/* Empty pages after a reset, so no stale completion carries the expected phase; outstanding requests keep their identifiers. */
static void nvme_queue_rewind(nvme_controller_t *controller, nvme_queue_t *queue) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    memory_set(queue->submission.virtual_address, 0, NVME_PAGE_SIZE);
    memory_set(queue->completion.virtual_address, 0, NVME_PAGE_SIZE);
    volatile uint8_t *doorbells = controller->registers + NVME_REGISTER_DOORBELLS;
    queue->submission_doorbell = (volatile uint32_t *)(doorbells + (2u * queue->id) * controller->doorbell_stride);
    queue->completion_doorbell = (volatile uint32_t *)(doorbells + (2u * queue->id + 1) * controller->doorbell_stride);
    queue->submission_tail = 0;
    queue->completion_head = 0;
    queue->expected_phase = NVME_COMPLETION_PHASE;
    spinlock_release_restore(&queue->lock, flags);
}

static volatile nvme_completion_entry_t *nvme_completion_slot(nvme_queue_t *queue) {
    return (volatile nvme_completion_entry_t *)queue->completion.virtual_address + queue->completion_head;
}

static int nvme_completion_ready(nvme_queue_t *queue) {
    return (nvme_completion_slot(queue)->identifier_phase_status & NVME_COMPLETION_PHASE) == queue->expected_phase;
}

/* An admin completion fills the controller's answer; stale ones from before a reset carry another identifier. */
static void nvme_admin_completion(nvme_controller_t *controller, uint32_t entry, uint32_t result) {
    if ((entry & NVME_COMPLETION_IDENTIFIER_MASK) != controller->admin_identifier || controller->admin_completed) return;
    controller->admin_status = (int)(entry >> NVME_COMPLETION_STATUS_SHIFT);
    controller->admin_result = result;
    __atomic_store_n(&controller->admin_completed, 1, __ATOMIC_RELEASE);
}

/* Ends every finished command of the queue and moves its head doorbell (Linux nvme_poll_cq); any context. */
static void nvme_queue_reap(nvme_queue_t *queue) {
    nvme_controller_t *controller = queue->controller;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    int consumed = 0;
    while (queue->completion.virtual_address && nvme_completion_ready(queue)) {
        volatile nvme_completion_entry_t *slot = nvme_completion_slot(queue);
        uint32_t entry = slot->identifier_phase_status, result = slot->result;
        queue->completion_head = (uint16_t)((queue->completion_head + 1) % queue->entries);
        if (queue->completion_head == 0) {
            queue->expected_phase ^= NVME_COMPLETION_PHASE;
            queue->wrapped = 1;
        }
        consumed = 1;
        uint32_t identifier = entry & NVME_COMPLETION_IDENTIFIER_MASK;
        if (queue->id == NVME_ADMIN_QUEUE_ID) { nvme_admin_completion(controller, entry, result); continue; }
        if (identifier >= queue->entries || !queue->requests[identifier]) continue;
        block_request_t *request = queue->requests[identifier];
        queue->requests[identifier] = NULL;
        queue->free_identifiers |= 1u << identifier;
        block_request_complete(request, (entry >> NVME_COMPLETION_STATUS_SHIFT) ? -1 : 0);
    }
    if (consumed) *queue->completion_doorbell = queue->completion_head;
    spinlock_release_restore(&queue->lock, flags);
    if (consumed && queue->id == NVME_ADMIN_QUEUE_ID) wait_queue_wake_all(&controller->admin_wait_queue);
}

/* The queues whose interrupt is the controller's vector: all of them on MSI or a shared INTx line. */
static void nvme_reap_shared(nvme_controller_t *controller) {
    nvme_queue_reap(&controller->admin_queue);
    for (uint32_t index = 0; index < controller->io_queue_count; index++)
        if (controller->io_queues[index].vector == NVME_NO_VECTOR) nvme_queue_reap(&controller->io_queues[index]);
}

static void nvme_controller_interrupt(void *context) { nvme_reap_shared(context); }

static void nvme_queue_interrupt(void *context) {
    nvme_queue_t *queue = context;
    if (queue->interrupt_cpu < 0) queue->interrupt_cpu = (int32_t)sched_current_cpu();
    nvme_queue_reap(queue);
}

static void nvme_reap_all(nvme_controller_t *controller) {
    nvme_queue_reap(&controller->admin_queue);
    for (uint32_t index = 0; index < controller->io_queue_count; index++) nvme_queue_reap(&controller->io_queues[index]);
}

static int nvme_admin_ready(void *context) {
    nvme_controller_t *controller = context;
    return controller->admin_completed || nvme_completion_ready(&controller->admin_queue);
}

/* The caller holds the admin lock; returns the NVMe status (0 = success) or NVME_STATUS_TIMED_OUT. */
static int nvme_admin_execute(nvme_controller_t *controller, nvme_submission_entry_t *command) {
    nvme_queue_t *queue = &controller->admin_queue;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    controller->admin_identifier = queue->submission_tail;
    controller->admin_completed = 0;
    command->command_dword0 = (command->command_dword0 & NVME_COMPLETION_IDENTIFIER_MASK) | (uint32_t)controller->admin_identifier << 16;
    ((nvme_submission_entry_t *)queue->submission.virtual_address)[queue->submission_tail] = *command;
    queue->submission_tail = (uint16_t)((queue->submission_tail + 1) % queue->entries);
    dma_memory_barrier();
    *queue->submission_doorbell = queue->submission_tail;
    spinlock_release_restore(&queue->lock, flags);
    // Stale completions from before a reset are skipped; a full queue of them counts as a timeout.
    for (uint32_t attempt = 0; attempt < NVME_ADMIN_QUEUE_ENTRIES && !controller->admin_completed; attempt++) {
        if (!block_command_wait(&controller->admin_wait_queue, nvme_admin_ready, controller, controller->interrupt_mode == PCI_INTERRUPT_NONE))
            return NVME_STATUS_TIMED_OUT;
        nvme_queue_reap(queue);
    }
    return controller->admin_completed ? controller->admin_status : NVME_STATUS_TIMED_OUT;
}

static int nvme_admin_locked(nvme_controller_t *controller, nvme_submission_entry_t *command) {
    sleep_lock_acquire(&controller->admin_lock);
    int status = nvme_admin_execute(controller, command);
    sleep_lock_release(&controller->admin_lock);
    return status;
}

static int nvme_identify(nvme_controller_t *controller, uint32_t structure, uint32_t namespace_id) {
    nvme_submission_entry_t command = { .command_dword0 = NVME_ADMIN_IDENTIFY, .namespace_id = namespace_id };
    command.data_pointer[0] = controller->identify_page.physical_address;
    command.command_specific[0] = structure;
    return nvme_admin_locked(controller, &command);
}

/* PRP1/PRP2, with the identifier's own PRP list when the bounce buffer (page-aligned, at most 64 KiB) spans more than two pages. */
static void nvme_set_data_pointers(nvme_queue_t *queue, uint32_t identifier, nvme_submission_entry_t *command) {
    const block_request_t *request = queue->requests[identifier];
    uint64_t buffer = request->buffer_physical_address, byte_count = request->sector_count * queue->namespaces[identifier]->sector_size;
    command->data_pointer[0] = buffer;
    if (byte_count <= NVME_PAGE_SIZE) return;
    if (byte_count <= 2 * NVME_PAGE_SIZE) {
        command->data_pointer[1] = buffer + NVME_PAGE_SIZE;
        return;
    }
    uint64_t *list = (uint64_t *)((uint8_t *)queue->prp_lists.virtual_address + identifier * NVME_PRP_LIST_BYTES);
    for (uint64_t covered = NVME_PAGE_SIZE, entry = 0; covered < byte_count; covered += NVME_PAGE_SIZE, entry++)
        list[entry] = buffer + covered;
    command->data_pointer[1] = queue->prp_lists.physical_address + identifier * NVME_PRP_LIST_BYTES;
}

typedef struct {
    uint32_t context_attributes;
    uint32_t block_count;
    uint64_t first_block;
} nvme_dataset_range_t;

/* The submission entry of a block request; a discard's one range sits in the identifier's PRP list. */
static void nvme_command_build(nvme_queue_t *queue, uint32_t identifier, nvme_submission_entry_t *command) {
    const block_request_t *request = queue->requests[identifier];
    const nvme_namespace_t *namespace_entry = queue->namespaces[identifier];
    static const uint8_t opcodes[] = { [BLOCK_OPERATION_READ] = NVME_IO_READ, [BLOCK_OPERATION_WRITE] = NVME_IO_WRITE,
                                       [BLOCK_OPERATION_FLUSH] = NVME_IO_FLUSH, [BLOCK_OPERATION_DISCARD] = NVME_IO_DATASET_MANAGEMENT };
    *command = (nvme_submission_entry_t){ .command_dword0 = opcodes[request->operation] | identifier << 16, .namespace_id = namespace_entry->id };
    if (request->operation == BLOCK_OPERATION_DISCARD) {
        uint64_t range_physical = queue->prp_lists.physical_address + identifier * NVME_PRP_LIST_BYTES;
        *(nvme_dataset_range_t *)((uint8_t *)queue->prp_lists.virtual_address + identifier * NVME_PRP_LIST_BYTES) =
            (nvme_dataset_range_t){ .block_count = (uint32_t)request->sector_count, .first_block = request->first_sector };
        command->data_pointer[0] = range_physical;
        command->command_specific[1] = NVME_DATASET_ATTRIBUTE_DEALLOCATE;   /* dword 10 holds the range count minus 1 = 0 */
        return;
    }
    if (request->operation == BLOCK_OPERATION_FLUSH) return;
    nvme_set_data_pointers(queue, identifier, command);
    command->command_specific[0] = (uint32_t)request->first_sector;
    command->command_specific[1] = (uint32_t)(request->first_sector >> 32);
    command->command_specific[2] = (uint32_t)request->sector_count - 1;
}

/* Writes the identifier's command at the tail and rings the doorbell; a fault-injected one only keeps its identifier. The caller holds the queue lock. */
static void nvme_queue_announce(nvme_queue_t *queue, uint32_t identifier) {
    if (queue->requests[identifier]->fault_injected) return;
    nvme_submission_entry_t command;
    nvme_command_build(queue, identifier, &command);
    ((nvme_submission_entry_t *)queue->submission.virtual_address)[queue->submission_tail] = command;
    queue->submission_tail = (uint16_t)((queue->submission_tail + 1) % queue->entries);
    dma_memory_barrier();
    *queue->submission_doorbell = queue->submission_tail;
}

static int nvme_issue_allowed(void *context) {
    nvme_controller_t *controller = context;
    return !controller->resetting || controller->failed;
}

static void nvme_queue_log(const nvme_queue_t *queue, const char *text, uint32_t cpu) {
    serial_puts("[NVMe] controller ");
    serial_put_decimal((uint64_t)queue->controller->index);
    serial_puts(": I/O queue ");
    serial_put_decimal(queue->id);
    serial_puts(text);
    serial_put_decimal(cpu);
    serial_puts("\n");
}

/* The evidence for one queue per CPU: its first command, its first wrap and the CPU its MSI-X vector first interrupted. */
static void nvme_queue_note(nvme_queue_t *queue, int first_use) {
    if (first_use) nvme_queue_log(queue, " in use, submitted on CPU ", sched_current_cpu());
    if (queue->wrapped && !queue->wrapped_logged) {
        queue->wrapped_logged = 1;
        nvme_queue_log(queue, " wrapped, entries: ", queue->entries);
    }
    if (queue->interrupt_logged || queue->interrupt_cpu < 0) return;
    queue->interrupt_logged = 1;
    nvme_queue_log(queue, " interrupts on CPU ", (uint32_t)queue->interrupt_cpu);
}

/* Thread context: waits out a reset, then hands the request to its CPU's queue (Linux nvme_queue_rq); the namespaces' queue depths add up to the identifiers. */
static void nvme_submit(block_device_t *disk, block_request_t *request) {
    nvme_namespace_t *namespace_entry = disk->driver_data;
    nvme_controller_t *controller = namespace_entry->controller;
    nvme_queue_t *queue = &controller->io_queues[request->hardware_queue % controller->io_queue_count];
    request->attempts = 1;
    for (;;) {
        wait_queue_wait(&controller->reset_wait_queue, nvme_issue_allowed, controller);
        uint64_t flags = spinlock_acquire_save(&queue->lock);
        if (controller->resetting && !controller->failed) { spinlock_release_restore(&queue->lock, flags); continue; }
        if (controller->failed || !queue->free_identifiers) {
            spinlock_release_restore(&queue->lock, flags);
            block_request_complete(request, -1);
            return;
        }
        uint32_t identifier = (uint32_t)__builtin_ctz(queue->free_identifiers);
        queue->free_identifiers &= ~(1u << identifier);
        queue->requests[identifier] = request;
        queue->namespaces[identifier] = namespace_entry;
        request->driver_generation = controller->reset_generation;
        nvme_queue_announce(queue, identifier);
        int first_use = !queue->used;
        queue->used = 1;
        spinlock_release_restore(&queue->lock, flags);
        nvme_queue_note(queue, first_use);
        if (request->fault_injected) serial_puts("[NVMe] fault self-test: an I/O command is not announced to the controller\n");
        return;
    }
}

static void nvme_poll(block_device_t *disk) { nvme_reap_all(((nvme_namespace_t *)disk->driver_data)->controller); }

static int nvme_reset(nvme_controller_t *controller);
static int nvme_create_io_queues(nvme_controller_t *controller);

/* After a reset every outstanding command goes out again at the new tail, or fails once its attempts are used up (Linux nvme_retry_req). */
static void nvme_queue_reissue(nvme_queue_t *queue, uint32_t generation, int controller_usable, int failure_status) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    for (uint32_t identifier = 0; identifier < queue->entries; identifier++) {
        block_request_t *request = queue->requests[identifier];
        if (!request) continue;
        request->fault_injected = 0;
        request->driver_generation = generation;
        if (controller_usable && ++request->attempts <= NVME_IO_ATTEMPTS) {
            nvme_queue_announce(queue, identifier);
            continue;
        }
        queue->requests[identifier] = NULL;
        queue->free_identifiers |= 1u << identifier;
        block_request_complete(request, controller_usable ? -1 : failure_status);
    }
    spinlock_release_restore(&queue->lock, flags);
}

/* Linux nvme_timeout ends in a controller reset: disabling the controller ends every command, then the queues are rebuilt and the commands reissued. */
static void nvme_recover(nvme_controller_t *controller) {
    serial_puts("[NVMe] command timed out, resetting the controller\n");
    __atomic_store_n(&controller->resetting, 1, __ATOMIC_SEQ_CST);
    uint32_t generation = __atomic_add_fetch(&controller->reset_generation, 1, __ATOMIC_SEQ_CST);
    sleep_lock_acquire(&controller->admin_lock);
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION, 0);
    SLEEP_UNTIL(!(nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_READY), controller->timeout_milliseconds);
    nvme_reap_all(controller);   // completions posted before the disable are real
    int usable = nvme_reset(controller) && nvme_create_io_queues(controller);
    sleep_lock_release(&controller->admin_lock);
    if (usable) serial_puts("[NVMe] controller reset done, queues rebuilt\n");
    else serial_puts("[NVMe] controller reset failed, controller disabled\n");
    if (!usable) controller->failed = 1;
    int failure_status = (nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_READY) ? BLOCK_TRANSFER_DEVICE_STUCK : -1;
    for (uint32_t index = 0; index < controller->io_queue_count; index++)
        nvme_queue_reissue(&controller->io_queues[index], generation, usable, failure_status);
    __atomic_store_n(&controller->resetting, 0, __ATOMIC_SEQ_CST);
    wait_queue_wake_all(&controller->reset_wait_queue);
}

/* A request that is still outstanding from before the latest reset gets a reset of its own; one that was reissued waits again. */
static void nvme_timeout(block_device_t *disk, block_request_t *request) {
    nvme_controller_t *controller = ((nvme_namespace_t *)disk->driver_data)->controller;
    nvme_reap_all(controller);
    if (block_request_completed(request)) {
        serial_puts("[NVMe] a completion arrived without its interrupt\n");
        return;
    }
    sleep_lock_acquire(&controller->recovery_lock);
    if (!block_request_completed(request) && !controller->failed && request->driver_generation == controller->reset_generation)
        nvme_recover(controller);
    sleep_lock_release(&controller->recovery_lock);
}

/* NVMe 2.0 section 3.6.2: a normal shutdown lets the drive save its mapping tables; namespaces share the controller. */
static void nvme_shut_down_controller(nvme_controller_t *controller) {
    if (controller->shut_down || controller->failed) return;
    controller->shut_down = 1;
    uint32_t configuration = nvme_read32(controller, NVME_REGISTER_CONFIGURATION) & ~NVME_CONFIGURATION_SHUTDOWN_MASK;
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION, configuration | NVME_CONFIGURATION_SHUTDOWN_NORMAL);
    // The specification gives no interrupt for shutdown completion, so the status register is re-read once per tick.
    if (!SLEEP_UNTIL((nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_SHUTDOWN_MASK) == NVME_STATUS_SHUTDOWN_COMPLETE,
                     NVME_SHUTDOWN_TIMEOUT_MILLISECONDS))
        serial_puts("[NVMe] shutdown did not complete in 5 s\n");
}

static void nvme_shutdown(block_device_t *device) {
    nvme_shut_down_controller(((nvme_namespace_t *)device->driver_data)->controller);
}

/* Read-only health and identity data for SMART tools; the ioctl layer allows only commands that move data from the controller. */
static int nvme_admin_passthrough(block_device_t *disk, block_nvme_admin_request_t *request) {
    nvme_controller_t *controller = ((nvme_namespace_t *)disk->driver_data)->controller;
    if (request->data_length > NVME_PAGE_SIZE || controller->failed) return -1;
    nvme_submission_entry_t command = { .command_dword0 = request->opcode, .namespace_id = request->namespace_id };
    command.data_pointer[0] = controller->identify_page.physical_address;
    for (int index = 0; index < 6; index++) command.command_specific[index] = request->command_dwords[index];
    sleep_lock_acquire(&controller->admin_lock);
    memory_set(controller->identify_page.virtual_address, 0, NVME_PAGE_SIZE);
    int status = nvme_admin_execute(controller, &command);
    if (status >= 0) {
        memory_copy(request->buffer, controller->identify_page.virtual_address, request->data_length);
        request->result = controller->admin_result;
    }
    sleep_lock_release(&controller->admin_lock);
    return status;
}

static int nvme_create_io_queue(nvme_controller_t *controller, nvme_queue_t *queue) {
    nvme_queue_rewind(controller, queue);
    uint32_t size_and_id = ((uint32_t)(queue->entries - 1) << 16) | queue->id;
    uint32_t vector_index = queue->vector == NVME_NO_VECTOR ? 0 : queue->id;
    nvme_submission_entry_t completion = { .command_dword0 = NVME_ADMIN_CREATE_COMPLETION_QUEUE };
    completion.data_pointer[0] = queue->completion.physical_address;
    completion.command_specific[0] = size_and_id;
    completion.command_specific[1] = vector_index << NVME_QUEUE_VECTOR_SHIFT | NVME_QUEUE_PHYSICALLY_CONTIGUOUS | NVME_QUEUE_INTERRUPTS_ENABLED;
    if (nvme_admin_execute(controller, &completion) != 0) return 0;
    nvme_submission_entry_t submission = { .command_dword0 = NVME_ADMIN_CREATE_SUBMISSION_QUEUE };
    submission.data_pointer[0] = queue->submission.physical_address;
    submission.command_specific[0] = size_and_id;
    submission.command_specific[1] = ((uint32_t)queue->id << 16) | NVME_QUEUE_PHYSICALLY_CONTIGUOUS;
    return nvme_admin_execute(controller, &submission) == 0;
}

/* Set Features (Number of Queues) first, as after every reset; the caller holds the admin lock. */
static int nvme_create_io_queues(nvme_controller_t *controller) {
    uint32_t wanted = controller->io_queue_count - 1;
    nvme_submission_entry_t features = { .command_dword0 = NVME_ADMIN_SET_FEATURES };
    features.command_specific[0] = NVME_FEATURE_NUMBER_OF_QUEUES;
    features.command_specific[1] = wanted << 16 | wanted;
    if (nvme_admin_execute(controller, &features) != 0) return 0;
    uint32_t granted = controller->admin_result;
    if ((granted & 0xFFFF) < wanted || (granted >> 16) < wanted) return 0;
    for (uint32_t index = 0; index < controller->io_queue_count; index++)
        if (!nvme_create_io_queue(controller, &controller->io_queues[index])) return 0;
    return 1;
}

/* Disables the controller, installs the admin queues and enables it again (NVMe 1.4 section 7.6.1). */
static int nvme_reset(nvme_controller_t *controller) {
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION, 0);
    if (!SLEEP_UNTIL(!(nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_READY), controller->timeout_milliseconds)) return 0;
    nvme_queue_rewind(controller, &controller->admin_queue);
    nvme_write32(controller, NVME_REGISTER_ADMIN_ATTRIBUTES, ((uint32_t)(NVME_ADMIN_QUEUE_ENTRIES - 1) << 16) | (NVME_ADMIN_QUEUE_ENTRIES - 1));
    nvme_write64(controller, NVME_REGISTER_ADMIN_SUBMISSION, controller->admin_queue.submission.physical_address);
    nvme_write64(controller, NVME_REGISTER_ADMIN_COMPLETION, controller->admin_queue.completion.physical_address);
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION,
                 NVME_CONFIGURATION_ENABLE | NVME_CONFIGURATION_SUBMISSION_SIZE | NVME_CONFIGURATION_COMPLETION_SIZE);
    if (!SLEEP_UNTIL(nvme_read32(controller, NVME_REGISTER_STATUS) & (NVME_STATUS_READY | NVME_STATUS_FATAL), controller->timeout_milliseconds)) return 0;
    return !(nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_FATAL);
}

/* Keeps the model number (MN) of Identify Controller for every namespace's /sys/block/<disk>/model. */
static void nvme_model_store(nvme_controller_t *controller) {
    const char *identify = (const char *)controller->identify_page.virtual_address;
    block_model_append(controller->model, identify + NVME_CONTROLLER_MODEL_OFFSET, NVME_CONTROLLER_MODEL_LENGTH);
    serial_puts("[NVMe] controller ");
    serial_put_decimal((uint64_t)controller->index);
    serial_puts(": ");
    serial_puts(controller->model);
    serial_puts("\n");
}

static void nvme_append_decimal(char *name, int *length, uint32_t value) {
    char digits[10];
    int digit_count = 0;
    do { digits[digit_count++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (digit_count && *length < BLOCK_DEVICE_NAME_LENGTH - 1) name[(*length)++] = digits[--digit_count];
    name[*length] = '\0';
}

static void nvme_namespace_name(char name[BLOCK_DEVICE_NAME_LENGTH], const nvme_controller_t *controller, uint32_t namespace_id) {
    int length = 0;
    const char *prefix = "nvme";
    while (prefix[length]) { name[length] = prefix[length]; length++; }
    nvme_append_decimal(name, &length, (uint32_t)controller->index);
    name[length++] = 'n';
    nvme_append_decimal(name, &length, namespace_id);
}

static void nvme_register_namespace(nvme_controller_t *controller, uint32_t namespace_id) {
    if (nvme_namespaces_used >= NVME_NAMESPACE_MAXIMUM || nvme_identify(controller, NVME_IDENTIFY_NAMESPACE, namespace_id) != 0) return;
    const uint8_t *identify = (const uint8_t *)controller->identify_page.virtual_address;
    uint64_t sector_count = *(const uint64_t *)identify;
    if (!sector_count) return;
    uint32_t format_index = identify[NVME_NAMESPACE_FORMAT_OFFSET] & NVME_FORMAT_INDEX_MASK;
    uint32_t format = *(const uint32_t *)(identify + NVME_NAMESPACE_FORMATS_OFFSET + 4 * format_index);
    uint32_t sector_shift = (format >> NVME_FORMAT_SECTOR_SHIFT_BIT) & 0xFF;
    if (sector_shift < NVME_SECTOR_SHIFT_MINIMUM || sector_shift > NVME_SECTOR_SHIFT_MAXIMUM) return;
    uint32_t sector_size = 1u << sector_shift;

    nvme_namespace_t *namespace_entry = &nvme_namespaces[nvme_namespaces_used++];
    *namespace_entry = (nvme_namespace_t){ .controller = controller, .id = namespace_id, .sector_size = sector_size };
    block_device_t description = {
        .driver_name = "NVMe",
        .sector_size = sector_size,
        .sector_count = sector_count,
        .maximum_sectors_per_transfer = controller->maximum_transfer_bytes / sector_size,
        .submit = nvme_submit,
        .poll = nvme_poll,
        .timeout = nvme_timeout,
        .queue_depth = (controller->io_queue_entries - 1) / controller->namespace_count,
        .hardware_queue_count = controller->io_queue_count,
        .volatile_write_cache = (uint8_t)controller->volatile_write_cache,
        .discard_supported = (uint8_t)controller->discard_supported,
        .polled = controller->interrupt_mode == PCI_INTERRUPT_NONE,
        .maximum_discard_sectors = NVME_DISCARD_SECTORS_MAXIMUM,
        .injected_timeouts = controller->index == 0 && nvme_namespaces_used == 1 && boot_parameters_self_test("faults"),
        .shutdown = nvme_shutdown,
        .nvme_admin_command = nvme_admin_passthrough,
        .nvme_namespace_id = namespace_id,
        .driver_data = namespace_entry,
    };
    nvme_namespace_name(description.name, controller, namespace_id);
    block_model_append(description.model, controller->model, BLOCK_MODEL_LENGTH);
    block_device_register(&description);
}

static void nvme_free_buffer(dma_buffer_t *buffer) {
    if (buffer->physical_address) dma_free(buffer->physical_address, 1);
    *buffer = (dma_buffer_t){ 0 };
}

static void nvme_queue_release(nvme_queue_t *queue) {
    if (queue->vector != NVME_NO_VECTOR) idt_register_handler((uint8_t)queue->vector, NULL, NULL);
    nvme_free_buffer(&queue->submission);
    nvme_free_buffer(&queue->completion);
    nvme_free_buffer(&queue->prp_lists);
}

/* Error path: gives back the slot, the interrupts and every queue page; the MMIO window mapping stays reserved. */
static void nvme_controller_release(nvme_controller_t *controller) {
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION, 0);
    pci_detach_interrupt(controller->pci_device, nvme_controller_interrupt, controller);
    nvme_queue_release(&controller->admin_queue);
    for (uint32_t index = 0; controller->io_queues && index < controller->io_queue_count; index++) nvme_queue_release(&controller->io_queues[index]);
    kfree(controller->io_queues);
    nvme_free_buffer(&controller->identify_page);
    nvme_controllers_used--;
}

static uint32_t nvme_online_cpu_count(void) { return bit_count(sched_online_cpu_mask()); }

/* Queue n's interrupt goes to CPU n, the first CPU that submits on it; without MSI-X every queue shares the controller's vector. */
static void nvme_queue_route_interrupt(nvme_controller_t *controller, nvme_queue_t *queue) {
    if (queue->vector == NVME_NO_VECTOR) return;
    if (pci_enable_msix_on_cpu(controller->pci_device, queue->id, (uint8_t)queue->vector, per_cpu_blocks[queue->cpu].local_apic_id) == 0) return;
    idt_register_handler((uint8_t)queue->vector, NULL, NULL);
    queue->vector = NVME_NO_VECTOR;
}

static void nvme_queue_initialize(nvme_controller_t *controller, nvme_queue_t *queue, uint16_t id, uint16_t entries) {
    *queue = (nvme_queue_t){ .controller = controller, .lock = SPINLOCK_INITIALIZER, .id = id, .entries = entries,
                             .free_identifiers = nvme_all_identifiers(entries - 1u),
                             .vector = NVME_NO_VECTOR, .cpu = id ? (uint32_t)(id - 1) : 0, .interrupt_cpu = -1 };
}

/* One queue pair per online CPU, bounded by NVME_IO_QUEUE_MAXIMUM and the MSI-X table (entry 0 is the admin queue's). */
static int nvme_io_queues_allocate(nvme_controller_t *controller) {
    uint32_t count = nvme_online_cpu_count();
    uint16_t table_size = pci_msix_table_size(controller->pci_device);
    if (count > NVME_IO_QUEUE_MAXIMUM) count = NVME_IO_QUEUE_MAXIMUM;
    if (controller->interrupt_mode == PCI_INTERRUPT_MSIX && table_size > 1 && count > (uint32_t)table_size - 1) count = (uint32_t)table_size - 1;
    if (!count) count = 1;
    controller->io_queues = kmalloc(count * sizeof(nvme_queue_t));
    if (!controller->io_queues) return 0;
    controller->io_queue_count = count;
    for (uint32_t index = 0; index < count; index++) {
        nvme_queue_t *queue = &controller->io_queues[index];
        nvme_queue_initialize(controller, queue, (uint16_t)(index + 1), (uint16_t)controller->io_queue_entries);
        if (controller->interrupt_mode == PCI_INTERRUPT_MSIX) queue->vector = idt_allocate_vector(nvme_queue_interrupt, queue);
        nvme_queue_route_interrupt(controller, queue);
        if (!nvme_queue_allocate(queue, 1)) return 0;
    }
    return 1;
}

static void nvme_queues_log(const nvme_controller_t *controller) {
    serial_puts("[NVMe] controller ");
    serial_put_decimal((uint64_t)controller->index);
    serial_puts(": ");
    serial_put_decimal(controller->io_queue_count);
    serial_puts(" I/O queue pairs of ");
    serial_put_decimal(controller->io_queue_entries);
    serial_puts(controller->io_queue_count && controller->io_queues[0].vector != NVME_NO_VECTOR ? " entries, one MSI-X vector per queue\n"
                                                                                              : " entries, one shared interrupt\n");
}

/* Identify Controller: model, write cache, Dataset Management and the transfer limit (MDTS, at most one bounce buffer). */
static uint32_t nvme_controller_identity_read(nvme_controller_t *controller) {
    nvme_model_store(controller);
    const uint8_t *identify = (const uint8_t *)controller->identify_page.virtual_address;
    uint32_t transfer_size_shift = identify[NVME_CONTROLLER_TRANSFER_SIZE_OFFSET];
    controller->volatile_write_cache = identify[NVME_CONTROLLER_WRITE_CACHE_OFFSET] & NVME_CONTROLLER_WRITE_CACHE_PRESENT;
    controller->discard_supported = (*(const uint16_t *)(identify + NVME_CONTROLLER_ONCS_OFFSET) & NVME_CONTROLLER_ONCS_DATASET_MANAGEMENT) != 0;
    controller->maximum_transfer_bytes = NVME_PAGE_SIZE * NVME_TRANSFER_PAGES_MAXIMUM;
    if (transfer_size_shift && (NVME_PAGE_SIZE << transfer_size_shift) < controller->maximum_transfer_bytes)
        controller->maximum_transfer_bytes = NVME_PAGE_SIZE << transfer_size_shift;
    return *(const uint32_t *)(identify + NVME_CONTROLLER_NAMESPACES_OFFSET);
}

/* Capabilities: doorbell stride, CAP.TO and the largest queue the controller takes (CAP.MQES); 0 when too small. */
static int nvme_capabilities_read(nvme_controller_t *controller) {
    uint64_t capabilities = nvme_read64(controller, NVME_REGISTER_CAPABILITIES);
    uint32_t maximum_entries = (uint32_t)(capabilities & NVME_CAPABILITY_MAXIMUM_QUEUE_MASK) + 1;
    controller->timeout_milliseconds = (uint32_t)(((capabilities >> NVME_CAPABILITY_TIMEOUT_SHIFT) & 0xFF) + 1) * NVME_TIMEOUT_UNIT_MILLISECONDS;
    controller->doorbell_stride = 4u << ((capabilities >> NVME_CAPABILITY_DOORBELL_STRIDE_SHIFT) & 0xF);
    controller->io_queue_entries = maximum_entries < NVME_IO_QUEUE_ENTRIES ? maximum_entries : NVME_IO_QUEUE_ENTRIES;
    return maximum_entries >= NVME_ADMIN_QUEUE_ENTRIES;
}

/* Reset, Identify, then the per-CPU queues; 0 or -errno with everything released. */
static int nvme_controller_start(nvme_controller_t *controller) {
    nvme_queue_initialize(controller, &controller->admin_queue, NVME_ADMIN_QUEUE_ID, NVME_ADMIN_QUEUE_ENTRIES);
    if (!nvme_capabilities_read(controller) || !dma_allocate(1, DMA_LIMIT_64_BIT, &controller->identify_page) ||
        !nvme_queue_allocate(&controller->admin_queue, 0) || !nvme_io_queues_allocate(controller)) return -ENOMEM;
    if (!nvme_reset(controller)) {
        serial_puts("[NVMe] controller reset failed\n");
        return -EIO;
    }
    sleep_lock_acquire(&controller->admin_lock);
    nvme_submission_entry_t identify = { .command_dword0 = NVME_ADMIN_IDENTIFY };
    identify.data_pointer[0] = controller->identify_page.physical_address;
    identify.command_specific[0] = NVME_IDENTIFY_CONTROLLER;
    int started = nvme_admin_execute(controller, &identify) == 0 && nvme_create_io_queues(controller);
    sleep_lock_release(&controller->admin_lock);
    if (!started) serial_puts("[NVMe] admin command failed\n");
    return started ? 0 : -EIO;
}

static int nvme_initialize_controller(device_t *model_device) {
    const pci_device_t *device = pci_device_of(model_device);
    if (nvme_controllers_used >= NVME_CONTROLLER_MAXIMUM) return -ENOSPC;
    pci_bar_t bar;
    if (!pci_read_bar(device, 0, &bar) || bar.is_io_space) return -ENODEV;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    nvme_controller_t *controller = &nvme_controllers[nvme_controllers_used];
    *controller = (nvme_controller_t){ .pci_device = device, .index = nvme_controllers_used++, .admin_lock = SLEEP_LOCK_INITIALIZER,
                                       .recovery_lock = SLEEP_LOCK_INITIALIZER, .admin_wait_queue = WAIT_QUEUE_INITIALIZER,
                                       .reset_wait_queue = WAIT_QUEUE_INITIALIZER };
    controller->registers = (volatile uint8_t *)vmm_map_mmio(bar.address, bar.size);
    if (!controller->registers) { nvme_controllers_used--; return -ENOMEM; }
    controller->interrupt_mode = pci_attach_interrupt(device, nvme_controller_interrupt, controller);
    int result = nvme_controller_start(controller);
    if (result != 0) {
        nvme_controller_release(controller);
        return result;
    }
    nvme_queues_log(controller);
    uint32_t namespace_count = nvme_controller_identity_read(controller);
    controller->namespace_count = namespace_count < 1 ? 1 : namespace_count < NVME_NAMESPACE_MAXIMUM ? namespace_count : NVME_NAMESPACE_MAXIMUM;
    for (uint32_t namespace_id = 1; namespace_id <= controller->namespace_count; namespace_id++)
        nvme_register_namespace(controller, namespace_id);
    model_device->driver_data = controller;
    return 0;
}

/* The block layer has drained every queue before this runs (block_io_suspend). */
static int nvme_suspend(device_t *device) {
    nvme_shut_down_controller(device->driver_data);
    return 0;
}

/* The shutdown disabled the controller: bring the queues back as after a timeout, and the MSI-X routes in case D3 lost them. */
static int nvme_resume(device_t *device) {
    nvme_controller_t *controller = device->driver_data;
    if (controller->failed) return -EIO;
    controller->shut_down = 0;
    for (uint32_t index = 0; index < controller->io_queue_count; index++) nvme_queue_route_interrupt(controller, &controller->io_queues[index]);
    sleep_lock_acquire(&controller->admin_lock);
    int resumed = nvme_reset(controller) && nvme_create_io_queues(controller);
    sleep_lock_release(&controller->admin_lock);
    return resumed ? 0 : -EIO;
}

static void nvme_driver_shutdown(device_t *device) { nvme_shut_down_controller(device->driver_data); }

static const device_power_operations_t nvme_power = { .suspend = nvme_suspend, .resume = nvme_resume };

static const pci_device_id_t nvme_identifiers[] = {
    PCI_CLASS_INTERFACE_ENTRY(NVME_PCI_CLASS_STORAGE, NVME_PCI_SUBCLASS_NVM, NVME_PCI_INTERFACE_NVME), PCI_TABLE_END,
};
static device_driver_t nvme_driver = {
    .name = "nvme", .bus = &pci_bus_type, .identifiers = nvme_identifiers, .probe = nvme_initialize_controller, .shutdown = nvme_driver_shutdown, .power = &nvme_power,
};

void nvme_initialize(void) { driver_register(&nvme_driver); }
