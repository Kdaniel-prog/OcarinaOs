/* kernel/drivers/gpu/virtio/virtio_gpu.c — VirtIO-GPU driver: control queue with several commands in flight, 2D and virgl 3D commands. See docs/drivers/graphics.md */
#include "virtio_gpu.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/bus/pci.h"
#include "hal/bus/virtio.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "sched/sched.h"
#include "lib/locks/sleep_lock.h"
#include <stdint.h>
#include <stddef.h>

#define ENODEV 19

/* Shared memory capability (virtio 1.2 section 4.1.4.7), which the common transport does not map */
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG    8
#define CAPABILITY_TYPE_OFFSET              3
#define CAPABILITY_BAR_OFFSET               4
#define CAPABILITY_ID_OFFSET                5
#define CAPABILITY_REGION_OFFSET            8
#define CAPABILITY_LENGTH_OFFSET            12
#define CAPABILITY_REGION_HIGH_OFFSET       16   /* struct virtio_pci_cap64 */
#define CAPABILITY_LENGTH_HIGH_OFFSET       20
#define PCI_BAR_COUNT                       6
#define VIRTIO_GPU_SHM_ID_HOST_VISIBLE      1

/* Feature bits (feature word 0) */
#define VIRTIO_GPU_F_VIRGL                  0
#define VIRTIO_GPU_F_EDID                   1
#define VIRTIO_GPU_F_RESOURCE_BLOB          3
#define VIRTIO_GPU_F_CONTEXT_INIT           4
#define VIRTIO_RING_F_INDIRECT_DESC         28
#define WANTED_FEATURES ((1u << VIRTIO_GPU_F_VIRGL) | (1u << VIRTIO_GPU_F_EDID) | (1u << VIRTIO_GPU_F_RESOURCE_BLOB) | \
                         (1u << VIRTIO_GPU_F_CONTEXT_INIT) | (1u << VIRTIO_RING_F_INDIRECT_DESC))

/* Device configuration */
#define CONFIG_EVENTS_READ                  0
#define CONFIG_EVENTS_CLEAR                 4
#define CONFIG_NUM_SCANOUTS                 8
#define CONFIG_NUM_CAPSETS                  12
#define VIRTIO_GPU_EVENT_DISPLAY            1U

/* Control queue: every command is one indirect descriptor, so slot i owns ring descriptor i (see graphics.md) */
#define CONTROL_QUEUE_INDEX                 0
#define CONTROL_QUEUE_SIZE_MAX              64
#define COMMAND_SLOT_MAX                    16
#define SLOT_TABLE_ENTRIES                  64     /* inline indirect table at the start of the slot page */
#define SLOT_COMMAND_OFFSET                 1024
#define SLOT_COMMAND_SIZE_MAX               512
#define SLOT_RESPONSE_OFFSET                1536
#define COMMAND_TIMEOUT_TICKS               3000   /* 30 s: a fenced 3D submission waits for the host GPU */
#define MEMORY_ENTRIES_PER_PAGE             (VIRTIO_GPU_PAGE_SIZE / sizeof(virtio_gpu_mem_entry_t))

/* Control queue commands and responses (virtio spec 5.7.6.7) */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO         0x0100
#define VIRTIO_GPU_CMD_UPDATE_CURSOR            0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR              0x0301
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D       0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF           0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT              0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH           0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D      0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING  0x0106
#define VIRTIO_GPU_CMD_GET_CAPSET_INFO          0x0108
#define VIRTIO_GPU_CMD_GET_CAPSET               0x0109
#define VIRTIO_GPU_CMD_GET_EDID                 0x010A
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB     0x010C
#define VIRTIO_GPU_CMD_CTX_CREATE               0x0200
#define VIRTIO_GPU_CMD_CTX_DESTROY              0x0201
#define VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE      0x0202
#define VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE      0x0203
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_3D       0x0204
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D      0x0205
#define VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D    0x0206
#define VIRTIO_GPU_CMD_SUBMIT_3D                0x0207
#define VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB        0x0208
#define VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB      0x0209
#define VIRTIO_GPU_RESP_OK_NODATA               0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO         0x1101
#define VIRTIO_GPU_RESP_OK_CAPSET_INFO          0x1102
#define VIRTIO_GPU_RESP_OK_CAPSET               0x1103
#define VIRTIO_GPU_RESP_OK_EDID                 0x1104
#define VIRTIO_GPU_RESP_OK_MAP_INFO             0x1106
#define VIRTIO_GPU_FLAG_FENCE                   1
#define VIRTIO_GPU_FLAG_INFO_RING_IDX           2
#define VIRTIO_GPU_MAX_SCANOUTS                 16
#define VIRTIO_GPU_CONTEXT_DEBUG_NAME_SIZE      64
#define EDID_BLOCK_SIZE                         1024
#define EDID_WIDTH_CENTIMETERS_OFFSET           21
#define EDID_HEIGHT_CENTIMETERS_OFFSET          22
#define MILLIMETERS_PER_CENTIMETER              10

/* Wire structures, field names as in the virtio spec. */
typedef struct __attribute__((packed)) {
    uint32_t type, flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx, padding[3];
} virtio_gpu_ctrl_hdr_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    struct __attribute__((packed)) { virtio_gpu_rectangle_t r; uint32_t enabled, flags; } pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} virtio_gpu_resp_display_info_t;
typedef struct __attribute__((packed)) { virtio_gpu_ctrl_hdr_t hdr; uint32_t scanout, padding; } virtio_gpu_get_edid_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t size, padding; uint8_t edid[EDID_BLOCK_SIZE];
} virtio_gpu_resp_edid_t;
typedef struct __attribute__((packed)) { virtio_gpu_ctrl_hdr_t hdr; uint32_t capset_index, padding; } virtio_gpu_get_capset_info_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t capset_id, capset_max_version, capset_max_size, padding;
} virtio_gpu_resp_capset_info_t;
typedef struct __attribute__((packed)) { virtio_gpu_ctrl_hdr_t hdr; uint32_t capset_id, capset_version; } virtio_gpu_get_capset_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t resource_id, format, width, height;
} virtio_gpu_resource_create_2d_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, padding;
} virtio_gpu_resource_create_3d_t;
typedef struct __attribute__((packed)) { virtio_gpu_ctrl_hdr_t hdr; uint32_t resource_id, padding; } virtio_gpu_resource_command_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t resource_id, nr_entries;
} virtio_gpu_resource_attach_backing_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; virtio_gpu_rectangle_t r; uint32_t scanout_id, resource_id;
} virtio_gpu_set_scanout_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; virtio_gpu_rectangle_t r; uint64_t offset; uint32_t resource_id, padding;
} virtio_gpu_transfer_to_host_2d_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; virtio_gpu_rectangle_t r; uint32_t resource_id, padding;
} virtio_gpu_resource_flush_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t nlen, context_init; char debug_name[VIRTIO_GPU_CONTEXT_DEBUG_NAME_SIZE];
} virtio_gpu_ctx_create_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; virtio_gpu_box_t box; uint64_t offset; uint32_t resource_id, level, stride, layer_stride;
} virtio_gpu_transfer_host_3d_t;
typedef struct __attribute__((packed)) { virtio_gpu_ctrl_hdr_t hdr; uint32_t size, padding; } virtio_gpu_cmd_submit_t;
typedef struct __attribute__((packed)) { uint64_t addr; uint32_t length, padding; } virtio_gpu_mem_entry_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t resource_id, blob_mem, blob_flags, nr_entries; uint64_t blob_id, size;
} virtio_gpu_resource_create_blob_t;
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr; uint32_t resource_id, padding; uint64_t offset;
} virtio_gpu_resource_map_blob_t;
typedef struct __attribute__((packed)) { virtio_gpu_ctrl_hdr_t hdr; uint32_t map_info, padding; } virtio_gpu_resp_map_info_t;

/* One command in flight: its page holds the indirect descriptor table, the command and the response. */
typedef struct {
    uint8_t      *page;                 /* allocated on first use, stored atomically (command_slot scans every slot) */
    uint64_t      physical_address;
    volatile virtqueue_descriptor_t *table;
    dma_buffer_t  long_table;           /* indirect table of a chain longer than SLOT_TABLE_ENTRIES */
    uint64_t      long_table_pages;
    uint32_t      entry_count;
    uint64_t      fence_id;             /* under queue_lock: fence of the command in flight, 0 once the device answered */
    int           completed;            /* set under queue_lock when the device answered */
    int           abandoned;            /* timed out: the device may still use the page, so it is never reused */
    int           next_free;
} command_slot_t;

/* Driver state */
static int device_active;
static int device_failed;
static int queue_ready;
static int control_interrupt_seen;
static uint32_t negotiated_features;
static device_t *gpu_virtio_device;
static virtio_device_t transport;
static virtqueue_t control_queue, cursor_queue;
static int cursor_ready;
static void *cursor_page;
static sleep_lock_t cursor_lock = SLEEP_LOCK_INITIALIZER;   /* the one cursor command and its page */
static virtio_gpu_display_t outputs[VIRTIO_GPU_MAX_SCANOUTS];
static uint64_t host_visible_physical;
static uint64_t host_visible_size;

static command_slot_t command_slots[COMMAND_SLOT_MAX];
static uint32_t slot_count;
static int free_slot_head = -1;
static spinlock_t slot_lock = SPINLOCK_INITIALIZER;    /* the free slot list */
/* The control ring, completions and fence ids; the interrupt handler completes commands under it. */
static spinlock_t queue_lock = SPINLOCK_INITIALIZER;
static wait_queue_t slot_wait_queue = WAIT_QUEUE_INITIALIZER;
static wait_queue_t completion_wait_queue = WAIT_QUEUE_INITIALIZER;
static uint8_t failed_command[SLOT_COMMAND_SIZE_MAX];   /* filled and dropped when no slot can be had */

static virtio_gpu_capset_t capsets[VIRTIO_GPU_MAX_CAPSETS];
static int capset_total;
static virtio_gpu_display_t display_info;
static uint32_t next_resource_id = VIRTIO_GPU_FIRST_FREE_RESOURCE_ID;
static uint64_t last_fence_id;

static void memory_zero(void *destination, uint64_t length) {
    uint8_t *bytes = (uint8_t *)destination;
    for (uint64_t index = 0; index < length; index++) bytes[index] = 0;
}

static uint64_t page_count_for_bytes(uint64_t bytes) { return (bytes + VIRTIO_GPU_PAGE_SIZE - 1) / VIRTIO_GPU_PAGE_SIZE; }
static int feature_negotiated(int bit) { return (int)((negotiated_features >> bit) & 1); }

/* ── Host-visible shared memory (stays unmapped in the kernel: only userspace maps blobs placed in it) ── */

static void host_visible_region_find(const pci_device_t *device, uint8_t capability) {
    uint8_t bar_index = pci_configuration_read8(device, (uint8_t)(capability + CAPABILITY_BAR_OFFSET));
    uint64_t region_offset = pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_REGION_OFFSET)) |
                             (uint64_t)pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_REGION_HIGH_OFFSET)) << 32;
    uint64_t region_length = pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_LENGTH_OFFSET)) |
                             (uint64_t)pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_LENGTH_HIGH_OFFSET)) << 32;
    pci_bar_t bar;
    if (bar_index >= PCI_BAR_COUNT || !region_length || !pci_read_bar(device, bar_index, &bar) || bar.is_io_space) return;
    host_visible_physical = bar.address + region_offset;
    host_visible_size = region_length;
}

static void shared_memory_capabilities_scan(const pci_device_t *device) {
    for (uint8_t capability = pci_find_capability(device, PCI_CAPABILITY_VENDOR, 0); capability;
         capability = pci_find_capability(device, PCI_CAPABILITY_VENDOR, capability)) {
        if (pci_configuration_read8(device, (uint8_t)(capability + CAPABILITY_TYPE_OFFSET)) == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG &&
            pci_configuration_read8(device, (uint8_t)(capability + CAPABILITY_ID_OFFSET)) == VIRTIO_GPU_SHM_ID_HOST_VISIBLE)
            host_visible_region_find(device, capability);
    }
}

/* ── Command slots: several commands in flight, each completed by the queue interrupt ── */

static void (*display_change_handler)(void);

void virtio_gpu_display_change_handler_set(void (*handler)(void)) { display_change_handler = handler; }

static void configuration_interrupt(void *context) {
    (void)context;
    if (display_change_handler) display_change_handler();
}

static int device_failed_get(void) { return __atomic_load_n(&device_failed, __ATOMIC_ACQUIRE); }

/* Marks every finished command, whichever thread waits for it; 1 if any finished. */
static int used_ring_drain(void) {
    uint32_t descriptor_index, length;
    int drained = 0;
    uint64_t flags = spinlock_acquire_save(&queue_lock);
    while (virtio_transport_queue_next_used(&control_queue, &descriptor_index, &length)) {
        if (descriptor_index < slot_count) {
            command_slots[descriptor_index].fence_id = 0;
            __atomic_store_n(&command_slots[descriptor_index].completed, 1, __ATOMIC_RELEASE);
        }
        drained = 1;
    }
    spinlock_release_restore(&queue_lock, flags);
    return drained;
}

/* Completes the control queue's commands; the cursor queue's waiter checks its own ring. */
static void control_queue_interrupt(void *context) {
    (void)context;
    __atomic_store_n(&control_interrupt_seen, 1, __ATOMIC_RELEASE);
    used_ring_drain();
    wait_queue_wake_all(&completion_wait_queue);
}

static int slot_available(void *context) {
    (void)context;
    return __atomic_load_n(&free_slot_head, __ATOMIC_ACQUIRE) >= 0 || device_failed_get();
}

static command_slot_t *slot_take(void) {
    command_slot_t *slot = NULL;
    uint64_t flags = spinlock_acquire_save(&slot_lock);
    if (free_slot_head >= 0) {
        slot = &command_slots[free_slot_head];
        __atomic_store_n(&free_slot_head, slot->next_free, __ATOMIC_RELEASE);
    }
    spinlock_release_restore(&slot_lock, flags);
    return slot;
}

/* Sleeps on the wait queue, never under slot_lock, until a slot is free or the device failed. */
static command_slot_t *slot_acquire(void) {
    for (;;) {
        if (device_failed_get()) return NULL;
        command_slot_t *slot = slot_take();
        if (slot) return slot;
        wait_queue_wait(&slot_wait_queue, slot_available, NULL);
    }
}

static void slot_release(command_slot_t *slot) {
    uint64_t flags = spinlock_acquire_save(&slot_lock);
    slot->next_free = free_slot_head;
    __atomic_store_n(&free_slot_head, (int)(slot - command_slots), __ATOMIC_RELEASE);
    spinlock_release_restore(&slot_lock, flags);
    wait_queue_wake_all(&slot_wait_queue);
}

static int slot_index(const command_slot_t *slot) { return (int)(slot - command_slots); }

static int slot_ready(void *context) {
    command_slot_t *slot = context;
    return __atomic_load_n(&slot->completed, __ATOMIC_ACQUIRE) || virtio_transport_queue_has_used(&control_queue);
}

static int slot_wait(command_slot_t *slot) {
    uint64_t deadline = tick_count + COMMAND_TIMEOUT_TICKS;
    for (;;) {
        if (used_ring_drain()) wait_queue_wake_all(&completion_wait_queue);
        if (__atomic_load_n(&slot->completed, __ATOMIC_ACQUIRE)) return 1;
        if (tick_count >= deadline) break;
        wait_queue_wait_timeout(&completion_wait_queue, slot_ready, slot, deadline);
    }
    slot->abandoned = 1;
    __atomic_store_n(&device_failed, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&slot_wait_queue);
    serial_puts("[VGPU] command timeout, device disabled.\n");
    return 0;
}

/* Returns the command area of a free slot; without one, a scratch buffer whose command then fails. */
static void *command_begin(uint32_t type, uint32_t length) {
    command_slot_t *slot = queue_ready && !device_failed_get() ? slot_acquire() : NULL;
    if (slot && !slot->page) {
        void *page = pmm_alloc();
        if (page) {
            slot->physical_address = (uint64_t)page;
            __atomic_store_n(&slot->page, (uint8_t *)phys_to_virt(slot->physical_address), __ATOMIC_RELEASE);
        }
    }
    if (slot && !slot->page) {
        slot_release(slot);
        slot = NULL;
    }
    uint8_t *command = failed_command;
    if (slot) {
        command = slot->page + SLOT_COMMAND_OFFSET;
        slot->table = (volatile virtqueue_descriptor_t *)slot->page;
        slot->entry_count = 0;
        __atomic_store_n(&slot->completed, 0, __ATOMIC_RELAXED);
    }
    memory_zero(command, length);
    ((virtio_gpu_ctrl_hdr_t *)command)->type = type;
    return command;
}

static command_slot_t *command_slot(const void *command) {
    for (uint32_t index = 0; index < slot_count; index++) {
        uint8_t *page = __atomic_load_n(&command_slots[index].page, __ATOMIC_ACQUIRE);
        if (page && page + SLOT_COMMAND_OFFSET == command) return &command_slots[index];
    }
    return NULL;
}

static virtio_gpu_ctrl_hdr_t *command_response(const command_slot_t *slot) {
    return (virtio_gpu_ctrl_hdr_t *)(slot->page + SLOT_RESPONSE_OFFSET);
}

static void command_end(command_slot_t *slot) {
    if (!slot || slot->abandoned) return;
    if (slot->long_table_pages) dma_free(slot->long_table.physical_address, slot->long_table_pages);
    slot->long_table_pages = 0;
    slot_release(slot);
}

/* Chains longer than the inline table get their own indirect table, at most QEMU's 1024 entries (VIRTQUEUE_MAX_SIZE). */
static int chain_reserve(command_slot_t *slot, uint64_t entry_count) {
    if (entry_count <= SLOT_TABLE_ENTRIES) return 1;
    if (entry_count > VIRTIO_GPU_CHAIN_MAX) return 0;
    uint64_t page_count = page_count_for_bytes(entry_count * sizeof(virtqueue_descriptor_t));
    if (!dma_allocate(page_count, DMA_LIMIT_64_BIT, &slot->long_table)) return 0;
    slot->long_table_pages = page_count;
    slot->table = (volatile virtqueue_descriptor_t *)slot->long_table.virtual_address;
    return 1;
}

static void chain_add(command_slot_t *slot, uint64_t physical_address, uint32_t length, uint16_t flags) {
    volatile virtqueue_descriptor_t *descriptor = &slot->table[slot->entry_count];
    descriptor->address = physical_address;
    descriptor->length = length;
    descriptor->flags = flags;
    descriptor->next = (uint16_t)(slot->entry_count + 1);
    if (slot->entry_count) slot->table[slot->entry_count - 1].flags |= VIRTQUEUE_DESCRIPTOR_NEXT;
    slot->entry_count++;
}

static void chain_add_command(command_slot_t *slot, uint32_t length) {
    chain_add(slot, slot->physical_address + SLOT_COMMAND_OFFSET, length, 0);
}

static void chain_add_response(command_slot_t *slot, uint32_t length) {
    chain_add(slot, slot->physical_address + SLOT_RESPONSE_OFFSET, length, VIRTQUEUE_DESCRIPTOR_WRITE);
}

/* Frees the single pages that entries first..end-1 point to, unless the device may still use them. */
static void chain_pages_free(const command_slot_t *slot, uint32_t first, uint32_t end) {
    if (slot->abandoned) return;
    for (uint32_t index = first; index < end; index++) pmm_free((void *)slot->table[index].address);
}

/* The slot's ring descriptor carries the whole chain as one indirect table. */
static int command_execute(command_slot_t *slot, uint32_t expected_response) {
    uint64_t table_physical = slot->long_table_pages ? slot->long_table.physical_address : slot->physical_address;
    volatile virtqueue_descriptor_t *descriptor = &control_queue.descriptors[slot_index(slot)];
    descriptor->address = table_physical;
    descriptor->length = slot->entry_count * (uint32_t)sizeof(virtqueue_descriptor_t);
    descriptor->flags = VIRTQUEUE_DESCRIPTOR_INDIRECT;
    command_response(slot)->type = 0;
    uint64_t flags = spinlock_acquire_save(&queue_lock);
    virtio_transport_queue_make_available(&control_queue, (uint16_t)slot_index(slot));
    virtio_transport_queue_notify(&control_queue);
    spinlock_release_restore(&queue_lock, flags);
    return slot_wait(slot) && command_response(slot)->type == expected_response;
}

static int command_send(command_slot_t *slot, uint32_t length, uint32_t response_length, uint32_t expected_response) {
    if (!slot) return 0;
    chain_add_command(slot, length);
    chain_add_response(slot, response_length);
    return command_execute(slot, expected_response);
}

static int command_finish(void *command, uint32_t length) {
    command_slot_t *slot = command_slot(command);
    int result = command_send(slot, length, sizeof(virtio_gpu_ctrl_hdr_t), VIRTIO_GPU_RESP_OK_NODATA);
    command_end(slot);
    return result;
}

/* The device answers a fenced command only after the fence signalled. */
static void command_fence(void *command, uint32_t context_id, uint64_t *fence_id) {
    command_slot_t *slot = command_slot(command);
    if (!slot) return;
    virtio_gpu_ctrl_hdr_t *header = command;
    header->flags |= VIRTIO_GPU_FLAG_FENCE;
    uint64_t flags = spinlock_acquire_save(&queue_lock);
    header->fence_id = slot->fence_id = ++last_fence_id;
    spinlock_release_restore(&queue_lock, flags);
    header->ctx_id = context_id;
    if (fence_id) __atomic_store_n(fence_id, header->fence_id, __ATOMIC_RELEASE);
}

/* ── Device queries at init ─────────────────────────────────────────────── */

static uint32_t device_configuration_read32(uint32_t offset) {
    return *(volatile uint32_t *)(transport.device_configuration + offset);
}

static void capsets_query(void) {
    uint32_t count = device_configuration_read32(CONFIG_NUM_CAPSETS);
    if (count > VIRTIO_GPU_MAX_CAPSETS) count = VIRTIO_GPU_MAX_CAPSETS;
    for (uint32_t index = 0; index < count; index++) {
        virtio_gpu_get_capset_info_t *command = command_begin(VIRTIO_GPU_CMD_GET_CAPSET_INFO, sizeof(*command));
        command->capset_index = index;
        command_slot_t *slot = command_slot(command);
        if (command_send(slot, sizeof(*command), sizeof(virtio_gpu_resp_capset_info_t), VIRTIO_GPU_RESP_OK_CAPSET_INFO)) {
            virtio_gpu_resp_capset_info_t *response = (virtio_gpu_resp_capset_info_t *)command_response(slot);
            capsets[capset_total].id = response->capset_id;
            capsets[capset_total].max_version = response->capset_max_version;
            capsets[capset_total].max_size = response->capset_max_size;
            capset_total++;
        }
        command_end(slot);
    }
}

static void display_query(void) {
    display_info.width = (uint32_t)fb_get_width();
    display_info.height = (uint32_t)fb_get_height();
    void *command = command_begin(VIRTIO_GPU_CMD_GET_DISPLAY_INFO, sizeof(virtio_gpu_ctrl_hdr_t));
    command_slot_t *slot = command_slot(command);
    if (command_send(slot, sizeof(virtio_gpu_ctrl_hdr_t), sizeof(virtio_gpu_resp_display_info_t), VIRTIO_GPU_RESP_OK_DISPLAY_INFO)) {
        virtio_gpu_resp_display_info_t *response = (virtio_gpu_resp_display_info_t *)command_response(slot);
        for (unsigned i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
            outputs[i] = (virtio_gpu_display_t){0};
            if (response->pmodes[i].enabled) {
                outputs[i].width = response->pmodes[i].r.width;
                outputs[i].height = response->pmodes[i].r.height;
            }
        }
        if (response->pmodes[0].enabled && response->pmodes[0].r.width && response->pmodes[0].r.height) {
            display_info.width = response->pmodes[0].r.width;
            display_info.height = response->pmodes[0].r.height;
        }
    }
    command_end(slot);
    if (!feature_negotiated(VIRTIO_GPU_F_EDID)) return;
    virtio_gpu_get_edid_t *edid_command = command_begin(VIRTIO_GPU_CMD_GET_EDID, sizeof(*edid_command));
    slot = command_slot(edid_command);
    if (command_send(slot, sizeof(*edid_command), sizeof(virtio_gpu_resp_edid_t), VIRTIO_GPU_RESP_OK_EDID)) {
        virtio_gpu_resp_edid_t *response = (virtio_gpu_resp_edid_t *)command_response(slot);
        display_info.width_millimeters = response->edid[EDID_WIDTH_CENTIMETERS_OFFSET] * MILLIMETERS_PER_CENTIMETER;
        display_info.height_millimeters = response->edid[EDID_HEIGHT_CENTIMETERS_OFFSET] * MILLIMETERS_PER_CENTIMETER;
    }
    command_end(slot);
}

/* Shows the firmware framebuffer through resource 1; the resource is pitch/4 wide so host strides match. */
static int firmware_scanout_setup(void) {
    uint32_t width = (uint32_t)fb_get_width();
    uint32_t height = (uint32_t)fb_get_height();
    uint32_t pitch = (uint32_t)fb_get_pitch();
    virtio_gpu_rectangle_t visible = { 0, 0, width, height };
    page_run_t framebuffer_run = { virt_to_phys(fb_get_base()), page_count_for_bytes((uint64_t)pitch * height), 0 };
    page_run_t *framebuffer_chunk = &framebuffer_run;
    page_runs_t framebuffer_memory = { &framebuffer_chunk, 1, 1, 1 };
    return virtio_gpu_resource_create_2d(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, pitch / 4, height) &&
           virtio_gpu_resource_attach_backing(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &framebuffer_memory) &&
           virtio_gpu_set_scanout(0, VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &visible) &&
           virtio_gpu_transfer_to_host_2d(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &visible, 0) &&
           virtio_gpu_resource_flush(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &visible);
}

/* Every command is one indirect descriptor, so indirect descriptors are required (QEMU offers them by default). */
static int transport_start(const pci_device_t *device) {
    if (!virtio_transport_map_regions(device, &transport)) { serial_puts("[VGPU] No modern transport.\n"); return 0; }
    shared_memory_capabilities_scan(device);
    int64_t accepted = virtio_transport_negotiate(&transport, WANTED_FEATURES);
    if (accepted < 0 || !((uint64_t)accepted & (1u << VIRTIO_RING_F_INDIRECT_DESC))) {
        virtio_transport_set_failed(&transport);
        serial_puts("[VGPU] Features rejected.\n");
        return 0;
    }
    negotiated_features = (uint32_t)accepted;
    if (!virtio_transport_attach_interrupt(device, &transport, control_queue_interrupt, NULL) ||
        !virtio_transport_setup_queue(&transport, CONTROL_QUEUE_INDEX, CONTROL_QUEUE_SIZE_MAX, &control_queue)) {
        virtio_transport_release(device, &transport);
        serial_puts("[VGPU] Control queue setup failed.\n");
        return 0;
    }
    if (!virtio_transport_attach_configuration_interrupt(device, &transport, configuration_interrupt, NULL))
        serial_puts("[VGPU] No display change interrupt: connector changes are not reported.\n");
    slot_count = control_queue.size < COMMAND_SLOT_MAX ? control_queue.size : COMMAND_SLOT_MAX;
    for (uint32_t index = slot_count; index > 0; index--) slot_release(&command_slots[index - 1]);
    cursor_ready = virtio_transport_setup_queue(&transport, 1, 16, &cursor_queue);
    virtio_transport_set_driver_ok(&transport);
    queue_ready = 1;
    return 1;
}

static int virtio_gpu_start(const pci_device_t *device) {
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    __atomic_store_n(&control_interrupt_seen, 0, __ATOMIC_RELEASE);
    if (!transport_start(device)) return 0;
    serial_puts("[VGPU] PCI ");
    serial_put_hex(device->vendor_id, 4);
    serial_puts(":");
    serial_put_hex(device->device_id, 4);
    serial_puts(" BARs mapped, control queue ready\n");

    if (feature_negotiated(VIRTIO_GPU_F_VIRGL)) capsets_query();
    display_query();
    if (!firmware_scanout_setup()) { serial_puts("[VGPU] Firmware scanout setup failed.\n"); return 0; }

    if (__atomic_load_n(&control_interrupt_seen, __ATOMIC_ACQUIRE))
        serial_puts("[VGPU] control interrupt received during initialization\n");
    device_active = 1;
    serial_puts("[VGPU] VirtIO-GPU ready.\n");
    if (feature_negotiated(VIRTIO_GPU_F_VIRGL)) {
        serial_puts("[VGPU] virgl 3D enabled, capsets: ");
        serial_put_decimal((uint64_t)capset_total);
        serial_puts(feature_negotiated(VIRTIO_GPU_F_CONTEXT_INIT) ? ", context init" : "");
        serial_puts(feature_negotiated(VIRTIO_GPU_F_RESOURCE_BLOB) ? ", blob resources" : "");
        serial_puts(host_visible_size ? ", host-visible memory" : "");
        serial_puts("\n");
    }
    serial_puts(transport.interrupt_mode == PCI_INTERRUPT_MSIX ? "[VGPU] control queue completes through MSI-X, "
                                                               : "[VGPU] control queue completes through INTx, ");
    serial_put_decimal(slot_count);
    serial_puts(" commands in flight\n");
    return 1;
}

/* One display device: a second virtio-gpu stays unbound until DRM supports several GPUs (GFX-5). */
static int virtio_gpu_probe(device_t *device) {
    if (gpu_virtio_device) return -ENODEV;
    if (!virtio_gpu_start(virtio_pci_device_of(device))) return -ENODEV;
    gpu_virtio_device = device;
    return 0;
}

static const virtio_device_id_t virtio_gpu_identifiers[] = { VIRTIO_ID_GPU, 0 };
static device_driver_t virtio_gpu_driver = {
    .name = "virtio_gpu", .bus = &virtio_bus_type, .identifiers = virtio_gpu_identifiers, .probe = virtio_gpu_probe,
};

void virtio_gpu_init(void) {
    if (!fb_get_base()) { serial_puts("[VGPU] No firmware framebuffer to attach.\n"); return; }
    driver_register(&virtio_gpu_driver);
    if (!gpu_virtio_device) serial_puts("[VGPU] Not found.\n");
}

int virtio_gpu_active(void) { return device_active && !device_failed_get(); }
int virtio_gpu_has_virgl(void) { return feature_negotiated(VIRTIO_GPU_F_VIRGL); }
int virtio_gpu_has_context_init(void) { return feature_negotiated(VIRTIO_GPU_F_CONTEXT_INIT); }
int virtio_gpu_has_resource_blob(void) { return feature_negotiated(VIRTIO_GPU_F_RESOURCE_BLOB); }
device_t *virtio_gpu_device(void) { return gpu_virtio_device; }

int virtio_gpu_host_visible_region(uint64_t *physical_address, uint64_t *size) {
    *physical_address = host_visible_physical;
    *size = host_visible_size;
    return host_visible_size != 0;
}
void virtio_gpu_display(virtio_gpu_display_t *display) { *display = display_info; }
int virtio_gpu_capset_count(void) { return capset_total; }
uint32_t virtio_gpu_resource_id_allocate(void) { return __atomic_fetch_add(&next_resource_id, 1, __ATOMIC_RELAXED); }

/* A fence is pending only while the command that carries it is in flight (at most COMMAND_SLOT_MAX of them). */
int virtio_gpu_fence_signalled(uint64_t fence_id) {
    if (fence_id == 0) return 1;
    uint64_t flags = spinlock_acquire_save(&queue_lock);
    int signalled = fence_id <= last_fence_id;
    for (uint32_t index = 0; signalled && index < slot_count; index++)
        if (command_slots[index].fence_id == fence_id) signalled = 0;
    spinlock_release_restore(&queue_lock, flags);
    return signalled;
}

int virtio_gpu_capset_info(int index, virtio_gpu_capset_t *capset) {
    if (index < 0 || index >= capset_total) return 0;
    *capset = capsets[index];
    return 1;
}

/* Fills the chain with page_count single pages after the entries already in it; 0 when memory runs out. */
static int chain_add_pages(command_slot_t *slot, uint64_t page_count, uint16_t flags) {
    uint32_t first = slot->entry_count;
    for (uint64_t index = 0; index < page_count; index++) {
        void *page = pmm_alloc();
        if (!page) {
            chain_pages_free(slot, first, slot->entry_count);
            slot->entry_count = first;
            return 0;
        }
        chain_add(slot, (uint64_t)page, VIRTIO_GPU_PAGE_SIZE, flags);
    }
    return 1;
}

/* The capset can exceed a page, so it lands in single pages after the response header. */
int virtio_gpu_capset_read(uint32_t capset_id, uint32_t version, void *destination, uint32_t size) {
    int index = 0;
    while (index < capset_total && capsets[index].id != capset_id) index++;
    if (index == capset_total) return 0;
    if (size > capsets[index].max_size) size = capsets[index].max_size;
    uint64_t page_count = page_count_for_bytes(capsets[index].max_size);
    virtio_gpu_get_capset_t *command = command_begin(VIRTIO_GPU_CMD_GET_CAPSET, sizeof(*command));
    command->capset_id = capset_id;
    command->capset_version = version;
    command_slot_t *slot = command_slot(command);
    int result = slot && chain_reserve(slot, page_count + 2);
    if (result) {
        chain_add_command(slot, sizeof(*command));
        chain_add_response(slot, sizeof(virtio_gpu_ctrl_hdr_t));
        result = chain_add_pages(slot, page_count, VIRTQUEUE_DESCRIPTOR_WRITE) && command_execute(slot, VIRTIO_GPU_RESP_OK_CAPSET);
    }
    for (uint32_t offset = 0; result && offset < size; offset++) {
        const uint8_t *page = phys_to_virt(slot->table[2 + offset / VIRTIO_GPU_PAGE_SIZE].address);
        ((uint8_t *)destination)[offset] = page[offset % VIRTIO_GPU_PAGE_SIZE];
    }
    if (slot) chain_pages_free(slot, 2, slot->entry_count);
    command_end(slot);
    return result;
}

/* ── Resources ──────────────────────────────────────────────────────────── */

int virtio_gpu_resource_create_2d(uint32_t resource_id, uint32_t format, uint32_t width, uint32_t height) {
    virtio_gpu_resource_create_2d_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_CREATE_2D, sizeof(*command));
    command->resource_id = resource_id;
    command->format = format;
    command->width = width;
    command->height = height;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_resource_create_3d(uint32_t resource_id, const virtio_gpu_resource_3d_t *parameters) {
    virtio_gpu_resource_create_3d_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, sizeof(*command));
    command->resource_id = resource_id;
    command->target = parameters->target;
    command->format = parameters->format;
    command->bind = parameters->bind;
    command->width = parameters->width;
    command->height = parameters->height;
    command->depth = parameters->depth;
    command->array_size = parameters->array_size;
    command->last_level = parameters->last_level;
    command->nr_samples = parameters->nr_samples;
    command->flags = parameters->flags;
    return command_finish(command, sizeof(*command));
}

/* Writes the memory-entry table into single pages already in the chain, MEMORY_ENTRIES_PER_PAGE entries each. */
static void memory_entries_fill(command_slot_t *slot, uint32_t first_entry, const page_runs_t *memory) {
    for (uint32_t index = 0; index < memory->run_count; index++) {
        volatile virtqueue_descriptor_t *descriptor = &slot->table[first_entry + index / MEMORY_ENTRIES_PER_PAGE];
        virtio_gpu_mem_entry_t *entry = (virtio_gpu_mem_entry_t *)phys_to_virt(descriptor->address) + index % MEMORY_ENTRIES_PER_PAGE;
        const page_run_t *run = page_runs_entry(memory, index);
        entry->addr = run->physical_address;
        entry->length = (uint32_t)(run->page_count * VIRTIO_GPU_PAGE_SIZE);
        entry->padding = 0;
        descriptor->length = (index % MEMORY_ENTRIES_PER_PAGE + 1) * (uint32_t)sizeof(virtio_gpu_mem_entry_t);
    }
}

/* The memory-entry table travels between command and response, one descriptor per page (Linux virtio_gpu_object_attach). */
static int command_finish_with_entries(void *command, uint32_t length, const page_runs_t *memory) {
    command_slot_t *slot = command_slot(command);
    uint64_t page_count = page_count_for_bytes((uint64_t)memory->run_count * sizeof(virtio_gpu_mem_entry_t));
    int result = slot && chain_reserve(slot, page_count + 2);
    if (result) {
        chain_add_command(slot, length);
        result = chain_add_pages(slot, page_count, 0);
    }
    if (result) {
        memory_entries_fill(slot, 1, memory);
        chain_add_response(slot, sizeof(virtio_gpu_ctrl_hdr_t));
        result = command_execute(slot, VIRTIO_GPU_RESP_OK_NODATA);
        chain_pages_free(slot, 1, slot->entry_count - 1);
    }
    command_end(slot);
    return result;
}

int virtio_gpu_resource_attach_backing(uint32_t resource_id, const page_runs_t *memory) {
    virtio_gpu_resource_attach_backing_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, sizeof(*command));
    command->resource_id = resource_id;
    command->nr_entries = memory->run_count;
    return command_finish_with_entries(command, sizeof(*command), memory);
}

int virtio_gpu_resource_unref(uint32_t resource_id) {
    virtio_gpu_resource_command_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_UNREF, sizeof(*command));
    command->resource_id = resource_id;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_set_scanout(uint32_t scanout_id, uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle) {
    virtio_gpu_set_scanout_t *command = command_begin(VIRTIO_GPU_CMD_SET_SCANOUT, sizeof(*command));
    command->r = *rectangle;
    command->scanout_id = scanout_id;
    command->resource_id = resource_id;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_transfer_to_host_2d(uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle, uint64_t offset) {
    virtio_gpu_transfer_to_host_2d_t *command = command_begin(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D, sizeof(*command));
    command->r = *rectangle;
    command->offset = offset;
    command->resource_id = resource_id;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_resource_flush(uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle) {
    virtio_gpu_resource_flush_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_FLUSH, sizeof(*command));
    command->r = *rectangle;
    command->resource_id = resource_id;
    return command_finish(command, sizeof(*command));
}

/* ── virgl 3D ───────────────────────────────────────────────────────────── */

int virtio_gpu_context_create(uint32_t context_id, uint32_t capset_id, const char *debug_name) {
    virtio_gpu_ctx_create_t *command = command_begin(VIRTIO_GPU_CMD_CTX_CREATE, sizeof(*command));
    command->hdr.ctx_id = context_id;
    command->context_init = capset_id;
    uint32_t length = 0;
    while (debug_name[length] && length < VIRTIO_GPU_CONTEXT_DEBUG_NAME_SIZE - 1) {
        command->debug_name[length] = debug_name[length];
        length++;
    }
    command->nlen = length;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_context_destroy(uint32_t context_id) {
    virtio_gpu_ctrl_hdr_t *command = command_begin(VIRTIO_GPU_CMD_CTX_DESTROY, sizeof(*command));
    command->ctx_id = context_id;
    return command_finish(command, sizeof(*command));
}

static int context_resource_command(uint32_t type, uint32_t context_id, uint32_t resource_id) {
    virtio_gpu_resource_command_t *command = command_begin(type, sizeof(*command));
    command->hdr.ctx_id = context_id;
    command->resource_id = resource_id;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_context_attach_resource(uint32_t context_id, uint32_t resource_id) {
    return context_resource_command(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, context_id, resource_id);
}

int virtio_gpu_context_detach_resource(uint32_t context_id, uint32_t resource_id) {
    return context_resource_command(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, context_id, resource_id);
}

static int transfer_3d(uint32_t type, const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id) {
    virtio_gpu_transfer_host_3d_t *command = command_begin(type, sizeof(*command));
    command_fence(command, transfer->context_id, fence_id);
    command->box = transfer->box;
    command->offset = transfer->offset;
    command->resource_id = transfer->resource_id;
    command->level = transfer->level;
    command->stride = transfer->stride;
    command->layer_stride = transfer->layer_stride;
    return command_finish(command, sizeof(*command));
}

int virtio_gpu_transfer_to_host_3d(const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id) {
    return transfer_3d(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, transfer, fence_id);
}

int virtio_gpu_transfer_from_host_3d(const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id) {
    return transfer_3d(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D, transfer, fence_id);
}

/* Runs needed to cover size bytes of the command stream. */
static uint32_t submission_run_count(const virtio_gpu_submission_t *submission) {
    uint64_t covered = 0;
    uint32_t count = 0;
    while (covered < submission->size && count < submission->commands->run_count)
        covered += page_runs_entry(submission->commands, count++)->page_count * VIRTIO_GPU_PAGE_SIZE;
    return covered >= submission->size ? count : 0;
}

/* The stream follows the command one descriptor per run; a fence-only submit (size 0) sends none, as Linux does. */
int virtio_gpu_submit_3d(const virtio_gpu_submission_t *submission, uint64_t *fence_id) {
    virtio_gpu_cmd_submit_t *command = command_begin(VIRTIO_GPU_CMD_SUBMIT_3D, sizeof(*command));
    command_fence(command, submission->context_id, fence_id);
    if (submission->ring_index >= 0) {
        command->hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
        command->hdr.ring_idx = (uint8_t)submission->ring_index;
    }
    command->size = submission->size;
    command_slot_t *slot = command_slot(command);
    uint32_t run_count = submission->size ? submission_run_count(submission) : 0;
    int result = slot && (run_count || !submission->size) && chain_reserve(slot, (uint64_t)run_count + 2);
    if (result) {
        chain_add_command(slot, sizeof(*command));
        uint64_t remaining = submission->size;
        for (uint32_t index = 0; index < run_count; index++) {
            const page_run_t *run = page_runs_entry(submission->commands, index);
            uint64_t length = run->page_count * VIRTIO_GPU_PAGE_SIZE < remaining ? run->page_count * VIRTIO_GPU_PAGE_SIZE : remaining;
            chain_add(slot, run->physical_address, (uint32_t)length, 0);
            remaining -= length;
        }
        chain_add_response(slot, sizeof(virtio_gpu_ctrl_hdr_t));
        result = command_execute(slot, VIRTIO_GPU_RESP_OK_NODATA);
    }
    command_end(slot);
    return result;
}

/* ── Blob resources ─────────────────────────────────────────────────────── */

int virtio_gpu_resource_create_blob(uint32_t resource_id, const virtio_gpu_blob_t *blob) {
    virtio_gpu_resource_create_blob_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB, sizeof(*command));
    command->hdr.ctx_id = blob->context_id;
    command->resource_id = resource_id;
    command->blob_mem = blob->blob_mem;
    command->blob_flags = blob->blob_flags;
    command->nr_entries = blob->guest_memory.run_count;
    command->blob_id = blob->blob_id;
    command->size = blob->size;
    return command_finish_with_entries(command, sizeof(*command), &blob->guest_memory);
}

int virtio_gpu_resource_map_blob(uint32_t resource_id, uint64_t offset) {
    virtio_gpu_resource_map_blob_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB, sizeof(*command));
    command->resource_id = resource_id;
    command->offset = offset;
    command_slot_t *slot = command_slot(command);
    int result = command_send(slot, sizeof(*command), sizeof(virtio_gpu_resp_map_info_t), VIRTIO_GPU_RESP_OK_MAP_INFO);
    command_end(slot);
    return result;
}

int virtio_gpu_resource_unmap_blob(uint32_t resource_id) {
    virtio_gpu_resource_command_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB, sizeof(*command));
    command->resource_id = resource_id;
    return command_finish(command, sizeof(*command));
}

/* Called under the DRM modeset lock. Device config events are acknowledged before reprobing. */
uint32_t virtio_gpu_outputs(virtio_gpu_display_t *displays, int refresh) {
    if (!transport.device_configuration) return 0;
    if (refresh) {
        if (!(device_configuration_read32(CONFIG_EVENTS_READ) & VIRTIO_GPU_EVENT_DISPLAY)) return 0;
        *(volatile uint32_t *)(transport.device_configuration + CONFIG_EVENTS_CLEAR) = VIRTIO_GPU_EVENT_DISPLAY;
        display_query();
    }
    uint32_t count = device_configuration_read32(CONFIG_NUM_SCANOUTS);
    if (count > VIRTIO_GPU_MAX_SCANOUTS) count = VIRTIO_GPU_MAX_SCANOUTS;
    for (unsigned i = 0; i < count; i++) displays[i] = outputs[i];
    return count;
}

static int cursor_completed(void *unused) {
    (void)unused;
    return virtio_transport_queue_has_used(&cursor_queue);
}

/* Called with cursor_lock held: queue 1 consumes a single read-only command. Never recycle its DMA page after a timeout. */
static int cursor_command_send(const virtio_gpu_cursor_t *cursor) {
    if (!cursor_ready || device_failed_get()) return 0;
    if (!cursor_page) cursor_page = pmm_alloc();
    if (!cursor_page) return 0;
    struct cursor_command {
        virtio_gpu_ctrl_hdr_t header;
        uint32_t scanout, x, y, padding;
        uint32_t resource, hot_x, hot_y, reserved;
    } *command = phys_to_virt((uint64_t)cursor_page);
    *command = (struct cursor_command){
        .header.type = cursor->move ? VIRTIO_GPU_CMD_MOVE_CURSOR : VIRTIO_GPU_CMD_UPDATE_CURSOR,
        .scanout = cursor->output, .x = cursor->x, .y = cursor->y,
        .resource = cursor->resource, .hot_x = cursor->hot_x, .hot_y = cursor->hot_y
    };
    volatile virtqueue_descriptor_t *descriptor = &cursor_queue.descriptors[0];
    descriptor->address = (uint64_t)cursor_page;
    descriptor->length = sizeof(*command);
    descriptor->flags = 0;
    virtio_transport_queue_make_available(&cursor_queue, 0);
    virtio_transport_queue_notify(&cursor_queue);
    uint32_t index, length;
    if (!wait_queue_wait_timeout(&completion_wait_queue, cursor_completed, NULL,
                                 tick_count + SYSTEM_TIMER_TICKS_PER_SECOND) ||
        !virtio_transport_queue_next_used(&cursor_queue, &index, &length) || index) {
        cursor_ready = 0;
        return 0;
    }
    return 1;
}

int virtio_gpu_cursor(const virtio_gpu_cursor_t *cursor) {
    sleep_lock_acquire(&cursor_lock);
    int sent = cursor_command_send(cursor);
    sleep_lock_release(&cursor_lock);
    return sent;
}
