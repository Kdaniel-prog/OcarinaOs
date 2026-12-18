/* kernel/drivers/storage/nvme/nvme.c — NVMe driver: controller reset, admin queues, Identify, one interrupt-driven I/O queue pair (see docs/drivers/storage.md). */
#include "nvme.h"
#include "block/block.h"
#include "hal/bus/pci.h"
#include "hal/cpu/poll.h"
#include "mm/physical/dma.h"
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
#define NVME_REGISTER_INTERRUPT_MASK_SET   0x0C
#define NVME_REGISTER_INTERRUPT_MASK_CLEAR 0x10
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

#define NVME_ADMIN_CREATE_SUBMISSION_QUEUE   0x01
#define NVME_ADMIN_CREATE_COMPLETION_QUEUE   0x05
#define NVME_ADMIN_IDENTIFY                  0x06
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
#define NVME_INTERRUPT_VECTOR_ZERO           1u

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
#define NVME_QUEUE_ENTRIES            16
#define NVME_ADMIN_QUEUE_ID           0
#define NVME_IO_QUEUE_ID              1
#define NVME_CONTROLLER_MAXIMUM       4
#define NVME_NAMESPACE_MAXIMUM        8
#define NVME_COMPLETION_PHASE         (1u << 16)
#define NVME_COMPLETION_STATUS_SHIFT  17
#define NVME_COMPLETION_IDENTIFIER_MASK 0xFFFFu
#define NVME_STATUS_TIMED_OUT         (-1)
#define NVME_IO_ATTEMPTS              2             /* a command cancelled by a controller reset is retried once */
#define NVME_SECTOR_SHIFT_MINIMUM     9
#define NVME_SECTOR_SHIFT_MAXIMUM     31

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

typedef struct {
    dma_buffer_t       submission;
    dma_buffer_t       completion;
    volatile uint32_t *submission_doorbell;
    volatile uint32_t *completion_doorbell;
    uint16_t           submission_tail;
    uint16_t           completion_head;
    uint32_t           expected_phase;
} nvme_queue_t;

typedef struct {
    const pci_device_t  *pci_device;
    volatile uint8_t    *registers;
    nvme_queue_t         admin_queue;
    nvme_queue_t         io_queue;
    dma_buffer_t         identify_page;
    char                 model[BLOCK_MODEL_LENGTH];
    dma_buffer_t         prp_list_page;
    pci_interrupt_mode_t interrupt_mode;
    wait_queue_t         completion_wait_queue;
    int                  index;
    int                  volatile_write_cache;   /* Identify Controller VWC: Flush is needed for durability */
    int                  discard_supported;      /* Identify Controller ONCS: Dataset Management */
    int                  failed;                 /* the reset failed: every later command fails at once */
    int                  shut_down;              /* CC.SHN done at power-off: no command reaches it again */
    int                  drop_next_io_command;   /* fault self-test: the next I/O command never reaches the controller */
} nvme_controller_t;

typedef struct {
    nvme_controller_t *controller;
    uint32_t           id;
} nvme_namespace_t;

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

static void nvme_page_zero(void *page) {
    for (uint32_t index = 0; index < NVME_PAGE_SIZE / sizeof(uint64_t); index++) ((volatile uint64_t *)page)[index] = 0;
}

/* A reset reuses the queue pages, emptied so that no stale completion carries the expected phase bit. */
static int nvme_queue_create(nvme_controller_t *controller, nvme_queue_t *queue, uint16_t queue_id, uint32_t doorbell_stride) {
    // nvme_release_controller frees whatever was allocated when this fails halfway.
    if ((!queue->submission.physical_address && !dma_allocate(1, DMA_LIMIT_64_BIT, &queue->submission)) ||
        (!queue->completion.physical_address && !dma_allocate(1, DMA_LIMIT_64_BIT, &queue->completion))) return 0;
    nvme_page_zero(queue->submission.virtual_address);
    nvme_page_zero(queue->completion.virtual_address);
    volatile uint8_t *doorbells = controller->registers + NVME_REGISTER_DOORBELLS;
    queue->submission_doorbell = (volatile uint32_t *)(doorbells + (2u * queue_id) * doorbell_stride);
    queue->completion_doorbell = (volatile uint32_t *)(doorbells + (2u * queue_id + 1) * doorbell_stride);
    queue->submission_tail = 0;
    queue->completion_head = 0;
    queue->expected_phase = NVME_COMPLETION_PHASE;
    return 1;
}

static volatile nvme_completion_entry_t *nvme_completion_slot(nvme_queue_t *queue) {
    return (volatile nvme_completion_entry_t *)queue->completion.virtual_address + queue->completion_head;
}

static int nvme_completion_ready(void *context) {
    nvme_queue_t *queue = context;
    return (nvme_completion_slot(queue)->identifier_phase_status & NVME_COMPLETION_PHASE) == queue->expected_phase;
}

/* MSI and INTx share one mask bit: masked here, unmasked by the next submission. A shared line is ours only with a new completion (Linux nvme_irq). */
static void nvme_interrupt(void *context) {
    nvme_controller_t *controller = context;
    if (controller->interrupt_mode != PCI_INTERRUPT_MSIX) {
        if (!nvme_completion_ready(&controller->admin_queue) && !nvme_completion_ready(&controller->io_queue)) return;
        nvme_write32(controller, NVME_REGISTER_INTERRUPT_MASK_SET, NVME_INTERRUPT_VECTOR_ZERO);
    }
    wait_queue_wake_all(&controller->completion_wait_queue);
}

/* Submits one command and sleeps until the completion with its identifier; returns the NVMe status (0 = success) or NVME_STATUS_TIMED_OUT. */
static int nvme_execute(nvme_controller_t *controller, nvme_queue_t *queue, nvme_submission_entry_t *command) {
    uint16_t identifier = queue->submission_tail;
    command->command_dword0 = (command->command_dword0 & NVME_COMPLETION_IDENTIFIER_MASK) | (uint32_t)identifier << 16;
    ((nvme_submission_entry_t *)queue->submission.virtual_address)[queue->submission_tail] = *command;
    queue->submission_tail = (uint16_t)((queue->submission_tail + 1) % NVME_QUEUE_ENTRIES);
    if (controller->interrupt_mode != PCI_INTERRUPT_MSIX) nvme_write32(controller, NVME_REGISTER_INTERRUPT_MASK_CLEAR, NVME_INTERRUPT_VECTOR_ZERO);
    dma_memory_barrier();
    if (queue == &controller->io_queue && controller->drop_next_io_command) {
        controller->drop_next_io_command = 0;
        serial_puts("[NVMe] fault self-test: an I/O command is not announced to the controller\n");
    } else {
        *queue->submission_doorbell = queue->submission_tail;
    }

    // Completions with another identifier are stale; a full queue of them counts as a timeout.
    for (uint32_t completion = 0; completion < NVME_QUEUE_ENTRIES; completion++) {
        if (!block_command_wait(&controller->completion_wait_queue, nvme_completion_ready, queue,
                                controller->interrupt_mode == PCI_INTERRUPT_NONE)) return NVME_STATUS_TIMED_OUT;
        uint32_t entry = nvme_completion_slot(queue)->identifier_phase_status;
        queue->completion_head = (uint16_t)((queue->completion_head + 1) % NVME_QUEUE_ENTRIES);
        if (queue->completion_head == 0) queue->expected_phase ^= NVME_COMPLETION_PHASE;
        *queue->completion_doorbell = queue->completion_head;
        if ((entry & NVME_COMPLETION_IDENTIFIER_MASK) == identifier) return (int)(entry >> NVME_COMPLETION_STATUS_SHIFT);
    }
    return NVME_STATUS_TIMED_OUT;
}

static int nvme_recover(nvme_controller_t *controller);

/* A timed-out command is cancelled by a controller reset before its buffer can be reused, then retried like Linux nvme_retry_req. */
static int nvme_execute_io(nvme_controller_t *controller, nvme_submission_entry_t *command) {
    for (int attempt = 0; attempt < NVME_IO_ATTEMPTS && !controller->failed; attempt++) {
        int status = nvme_execute(controller, &controller->io_queue, command);
        if (status != NVME_STATUS_TIMED_OUT) return status == 0 ? 0 : -1;
        int recovery = nvme_recover(controller);
        if (recovery != 0) return recovery;
    }
    return -1;
}

static int nvme_identify(nvme_controller_t *controller, uint32_t structure, uint32_t namespace_id) {
    nvme_submission_entry_t command = {0};
    command.command_dword0 = NVME_ADMIN_IDENTIFY;
    command.namespace_id = namespace_id;
    command.data_pointer[0] = controller->identify_page.physical_address;
    command.command_specific[0] = structure;
    return nvme_execute(controller, &controller->admin_queue, &command);
}

/* Fills PRP1/PRP2, using the controller's PRP list page when the buffer spans more than two pages. */
static void nvme_set_data_pointers(nvme_controller_t *controller, nvme_submission_entry_t *command,
                                   uint64_t buffer_physical_address, uint64_t byte_count) {
    command->data_pointer[0] = buffer_physical_address;
    uint64_t first_page_bytes = NVME_PAGE_SIZE - (buffer_physical_address & (NVME_PAGE_SIZE - 1));
    if (byte_count <= first_page_bytes) return;
    uint64_t next_page = buffer_physical_address + first_page_bytes;
    if (byte_count <= first_page_bytes + NVME_PAGE_SIZE) {
        command->data_pointer[1] = next_page;
        return;
    }
    uint64_t *prp_list = (uint64_t *)controller->prp_list_page.virtual_address;
    for (uint64_t covered = first_page_bytes, entry = 0; covered < byte_count; covered += NVME_PAGE_SIZE, entry++)
        prp_list[entry] = next_page + entry * NVME_PAGE_SIZE;
    command->data_pointer[1] = controller->prp_list_page.physical_address;
}

static int nvme_transfer(block_device_t *device, uint64_t first_sector, uint32_t sector_count,
                         uint64_t buffer_physical_address, uint32_t opcode) {
    nvme_namespace_t *namespace_entry = (nvme_namespace_t *)device->driver_data;
    nvme_controller_t *controller = namespace_entry->controller;
    nvme_submission_entry_t command = {0};
    command.command_dword0 = opcode;
    command.namespace_id = namespace_entry->id;
    nvme_set_data_pointers(controller, &command, buffer_physical_address, (uint64_t)sector_count * device->sector_size);
    command.command_specific[0] = (uint32_t)first_sector;
    command.command_specific[1] = (uint32_t)(first_sector >> 32);
    command.command_specific[2] = sector_count - 1;
    return nvme_execute_io(controller, &command);
}

static int nvme_read_sectors(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return nvme_transfer(device, first_sector, sector_count, buffer_physical_address, NVME_IO_READ);
}

static int nvme_write_sectors(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return nvme_transfer(device, first_sector, sector_count, buffer_physical_address, NVME_IO_WRITE);
}

typedef struct {
    uint32_t context_attributes;
    uint32_t block_count;
    uint64_t first_block;
} nvme_dataset_range_t;

/* Dataset Management with the Deallocate attribute and one range; the PRP list page is free under the block lock. */
static int nvme_discard(block_device_t *device, uint64_t first_sector, uint64_t sector_count) {
    nvme_namespace_t *namespace_entry = (nvme_namespace_t *)device->driver_data;
    nvme_controller_t *controller = namespace_entry->controller;
    *(nvme_dataset_range_t *)controller->prp_list_page.virtual_address =
        (nvme_dataset_range_t){ .block_count = (uint32_t)sector_count, .first_block = first_sector };
    nvme_submission_entry_t command = {0};
    command.command_dword0 = NVME_IO_DATASET_MANAGEMENT;
    command.namespace_id = namespace_entry->id;
    command.data_pointer[0] = controller->prp_list_page.physical_address;
    command.command_specific[1] = NVME_DATASET_ATTRIBUTE_DEALLOCATE;   /* dword 10 holds the range count minus 1 = 0 */
    return nvme_execute_io(controller, &command);
}

static int nvme_flush(block_device_t *device) {
    nvme_namespace_t *namespace_entry = (nvme_namespace_t *)device->driver_data;
    nvme_submission_entry_t command = {0};
    command.command_dword0 = NVME_IO_FLUSH;
    command.namespace_id = namespace_entry->id;
    return nvme_execute_io(namespace_entry->controller, &command);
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

static int nvme_create_io_queues(nvme_controller_t *controller) {
    nvme_submission_entry_t command = {0};
    uint32_t size_and_id = ((uint32_t)(NVME_QUEUE_ENTRIES - 1) << 16) | NVME_IO_QUEUE_ID;
    command.command_dword0 = NVME_ADMIN_CREATE_COMPLETION_QUEUE;
    command.data_pointer[0] = controller->io_queue.completion.physical_address;
    command.command_specific[0] = size_and_id;
    command.command_specific[1] = NVME_QUEUE_PHYSICALLY_CONTIGUOUS | NVME_QUEUE_INTERRUPTS_ENABLED;   // interrupt vector 0
    if (nvme_execute(controller, &controller->admin_queue, &command) != 0) return 0;

    nvme_submission_entry_t submission_command = {0};
    submission_command.command_dword0 = NVME_ADMIN_CREATE_SUBMISSION_QUEUE;
    submission_command.data_pointer[0] = controller->io_queue.submission.physical_address;
    submission_command.command_specific[0] = size_and_id;
    submission_command.command_specific[1] = ((uint32_t)NVME_IO_QUEUE_ID << 16) | NVME_QUEUE_PHYSICALLY_CONTIGUOUS;
    return nvme_execute(controller, &controller->admin_queue, &submission_command) == 0;
}

/* Disables the controller, installs the admin queues and enables it again (NVMe 1.4 section 7.6.1). */
static int nvme_reset(nvme_controller_t *controller) {
    uint64_t capabilities = nvme_read64(controller, NVME_REGISTER_CAPABILITIES);
    uint32_t timeout = (uint32_t)(((capabilities >> NVME_CAPABILITY_TIMEOUT_SHIFT) & 0xFF) + 1) * NVME_TIMEOUT_UNIT_MILLISECONDS;
    uint32_t doorbell_stride = 4u << ((capabilities >> NVME_CAPABILITY_DOORBELL_STRIDE_SHIFT) & 0xF);
    if ((capabilities & NVME_CAPABILITY_MAXIMUM_QUEUE_MASK) + 1 < NVME_QUEUE_ENTRIES) return 0;

    nvme_write32(controller, NVME_REGISTER_CONFIGURATION, 0);
    if (!SLEEP_UNTIL(!(nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_READY), timeout)) return 0;
    if (!nvme_queue_create(controller, &controller->admin_queue, NVME_ADMIN_QUEUE_ID, doorbell_stride) ||
        !nvme_queue_create(controller, &controller->io_queue, NVME_IO_QUEUE_ID, doorbell_stride)) return 0;

    nvme_write32(controller, NVME_REGISTER_ADMIN_ATTRIBUTES, ((uint32_t)(NVME_QUEUE_ENTRIES - 1) << 16) | (NVME_QUEUE_ENTRIES - 1));
    nvme_write64(controller, NVME_REGISTER_ADMIN_SUBMISSION, controller->admin_queue.submission.physical_address);
    nvme_write64(controller, NVME_REGISTER_ADMIN_COMPLETION, controller->admin_queue.completion.physical_address);
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION,
                 NVME_CONFIGURATION_ENABLE | NVME_CONFIGURATION_SUBMISSION_SIZE | NVME_CONFIGURATION_COMPLETION_SIZE);
    if (!SLEEP_UNTIL(nvme_read32(controller, NVME_REGISTER_STATUS) & (NVME_STATUS_READY | NVME_STATUS_FATAL), timeout)) return 0;
    return !(nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_FATAL);
}

/* Linux nvme_timeout ends in a controller reset: disabling the controller ends every command, then the queues are rebuilt. */
static int nvme_recover(nvme_controller_t *controller) {
    serial_puts("[NVMe] command timed out, resetting the controller\n");
    int recovered = nvme_reset(controller);
    if (recovered && !nvme_create_io_queues(controller)) recovered = 0;
    if (recovered) {
        serial_puts("[NVMe] controller reset done, queues rebuilt\n");
        return 0;
    }
    controller->failed = 1;
    serial_puts("[NVMe] controller reset failed, controller disabled\n");
    return (nvme_read32(controller, NVME_REGISTER_STATUS) & NVME_STATUS_READY) ? BLOCK_TRANSFER_DEVICE_STUCK : -1;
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

static void nvme_register_namespace(nvme_controller_t *controller, uint32_t namespace_id, uint32_t maximum_sectors_bytes) {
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
    namespace_entry->controller = controller;
    namespace_entry->id = namespace_id;
    block_device_t description = {
        .driver_name = "NVMe",
        .sector_size = sector_size,
        .sector_count = sector_count,
        .maximum_sectors_per_transfer = maximum_sectors_bytes / sector_size,
        .read = nvme_read_sectors,
        .write = nvme_write_sectors,
        .flush = controller->volatile_write_cache ? nvme_flush : NULL,
        .discard = controller->discard_supported ? nvme_discard : NULL,
        .maximum_discard_sectors = NVME_DISCARD_SECTORS_MAXIMUM,
        .shutdown = nvme_shutdown,
        .driver_data = namespace_entry,
    };
    int length = 0;
    const char *prefix = "nvme";
    while (prefix[length]) { description.name[length] = prefix[length]; length++; }
    nvme_append_decimal(description.name, &length, (uint32_t)controller->index);
    description.name[length++] = 'n';
    nvme_append_decimal(description.name, &length, namespace_id);
    block_model_append(description.model, controller->model, BLOCK_MODEL_LENGTH);
    block_device_register(&description);
}

static void nvme_free_buffer(dma_buffer_t *buffer) {
    if (buffer->physical_address) dma_free(buffer->physical_address, 1);
    buffer->physical_address = 0;
    buffer->virtual_address = NULL;
}

/* Error path: gives back the slot, the interrupt and every queue page; the MMIO window mapping stays reserved. */
static void nvme_release_controller(nvme_controller_t *controller) {
    nvme_write32(controller, NVME_REGISTER_CONFIGURATION, 0);
    pci_detach_interrupt(controller->pci_device, nvme_interrupt, controller);
    nvme_free_buffer(&controller->admin_queue.submission);
    nvme_free_buffer(&controller->admin_queue.completion);
    nvme_free_buffer(&controller->io_queue.submission);
    nvme_free_buffer(&controller->io_queue.completion);
    nvme_free_buffer(&controller->identify_page);
    nvme_free_buffer(&controller->prp_list_page);
    nvme_controllers_used--;
}

static int nvme_initialize_controller(device_t *model_device) {
    const pci_device_t *device = pci_device_of(model_device);
    if (nvme_controllers_used >= NVME_CONTROLLER_MAXIMUM) return -ENOSPC;
    pci_bar_t bar;
    if (!pci_read_bar(device, 0, &bar) || bar.is_io_space) return -ENODEV;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    nvme_controller_t *controller = &nvme_controllers[nvme_controllers_used];
    *controller = (nvme_controller_t){ .pci_device = device, .index = nvme_controllers_used++ };
    controller->registers = (volatile uint8_t *)vmm_map_mmio(bar.address, bar.size);
    if (!controller->registers) { nvme_controllers_used--; return -ENOMEM; }
    controller->interrupt_mode = pci_attach_interrupt(device, nvme_interrupt, controller);
    if (!dma_allocate(1, DMA_LIMIT_64_BIT, &controller->identify_page) || !dma_allocate(1, DMA_LIMIT_64_BIT, &controller->prp_list_page)) {
        nvme_release_controller(controller);
        return -ENOMEM;
    }
    if (!nvme_reset(controller)) {
        serial_puts("[NVMe] controller reset failed\n");
        nvme_release_controller(controller);
        return -EIO;
    }
    if (nvme_identify(controller, NVME_IDENTIFY_CONTROLLER, 0) != 0 || !nvme_create_io_queues(controller)) {
        serial_puts("[NVMe] admin command failed\n");
        nvme_release_controller(controller);
        return -EIO;
    }
    nvme_model_store(controller);
    controller->drop_next_io_command = controller->index == 0 && boot_parameters_self_test("faults");
    const uint8_t *identify = (const uint8_t *)controller->identify_page.virtual_address;
    uint32_t transfer_size_shift = identify[NVME_CONTROLLER_TRANSFER_SIZE_OFFSET];
    uint32_t namespace_count = *(const uint32_t *)(identify + NVME_CONTROLLER_NAMESPACES_OFFSET);
    controller->volatile_write_cache = identify[NVME_CONTROLLER_WRITE_CACHE_OFFSET] & NVME_CONTROLLER_WRITE_CACHE_PRESENT;
    controller->discard_supported = (*(const uint16_t *)(identify + NVME_CONTROLLER_ONCS_OFFSET) & NVME_CONTROLLER_ONCS_DATASET_MANAGEMENT) != 0;
    uint32_t maximum_transfer_bytes = NVME_PAGE_SIZE * (NVME_PAGE_SIZE / sizeof(uint64_t));
    if (transfer_size_shift && (NVME_PAGE_SIZE << transfer_size_shift) < maximum_transfer_bytes)
        maximum_transfer_bytes = NVME_PAGE_SIZE << transfer_size_shift;
    for (uint32_t namespace_id = 1; namespace_id <= namespace_count && namespace_id <= NVME_NAMESPACE_MAXIMUM; namespace_id++)
        nvme_register_namespace(controller, namespace_id, maximum_transfer_bytes);
    model_device->driver_data = controller;
    return 0;
}

static int nvme_suspend(device_t *device) {
    nvme_shut_down_controller(device->driver_data);
    return 0;
}

/* The shutdown disabled the controller: bring the admin and I/O queues back as after a command timeout. */
static int nvme_resume(device_t *device) {
    nvme_controller_t *controller = device->driver_data;
    if (controller->failed) return -EIO;
    controller->shut_down = 0;
    return nvme_reset(controller) && nvme_create_io_queues(controller) ? 0 : -EIO;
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
