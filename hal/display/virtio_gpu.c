/* hal/display/virtio_gpu.c — VirtIO-GPU driver: PCI transport, control queue, 2D and virgl 3D commands. See docs/drivers/graphics.md */
#include "virtio_gpu.h"
#include "fb.h"
#include "platform/serial.h"
#include "cpu/port_io.h"
#include "bus/pci.h"
#include "bus/virtio.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "lib/sleep_lock.h"
#include <stdint.h>
#include <stddef.h>

#define ENODEV 19

#define MEMORY_PAGE_SIZE          4096ULL

/* VirtIO PCI vendor capability (virtio spec 4.1.4) */
#define VIRTIO_PCI_CAP_COMMON_CFG             1
#define VIRTIO_PCI_CAP_NOTIFY_CFG             2
#define VIRTIO_PCI_CAP_DEVICE_CFG             4
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG      8
#define CAPABILITY_TYPE_OFFSET                3
#define CAPABILITY_BAR_OFFSET                 4
#define CAPABILITY_ID_OFFSET                  5
#define CAPABILITY_REGION_OFFSET              8
#define CAPABILITY_LENGTH_OFFSET              12
#define CAPABILITY_NOTIFY_MULTIPLIER_OFFSET   16
#define CAPABILITY_REGION_HIGH_OFFSET         16   /* struct virtio_pci_cap64 */
#define CAPABILITY_LENGTH_HIGH_OFFSET         20
#define PCI_BAR_COUNT                         6
#define VIRTIO_GPU_SHM_ID_HOST_VISIBLE        1

/* Modern common configuration registers (struct virtio_pci_common_cfg) */
#define COMMON_DEVICE_FEATURE_SELECT  0x00
#define COMMON_DEVICE_FEATURE         0x04
#define COMMON_DRIVER_FEATURE_SELECT  0x08
#define COMMON_DRIVER_FEATURE         0x0C
#define COMMON_MSIX_CONFIG            0x10
#define COMMON_DEVICE_STATUS          0x14
#define COMMON_QUEUE_SELECT           0x16
#define COMMON_QUEUE_SIZE             0x18
#define COMMON_QUEUE_MSIX_VECTOR      0x1A
#define COMMON_QUEUE_ENABLE           0x1C
#define COMMON_QUEUE_NOTIFY_OFFSET    0x1E
#define COMMON_QUEUE_DESCRIPTOR       0x20
#define COMMON_QUEUE_DRIVER           0x28
#define COMMON_QUEUE_DEVICE           0x30
#define VIRTIO_MSI_NO_VECTOR          0xFFFF

/* Legacy I/O port registers */
#define LEGACY_DEVICE_FEATURES  0
#define LEGACY_DRIVER_FEATURES  4
#define LEGACY_QUEUE_ADDRESS    8
#define LEGACY_QUEUE_SIZE       12
#define LEGACY_QUEUE_SELECT     14
#define LEGACY_QUEUE_NOTIFY     16
#define LEGACY_DEVICE_STATUS    18
#define LEGACY_DEVICE_CONFIG    20

#define STATUS_ACKNOWLEDGE  1
#define STATUS_DRIVER       2
#define STATUS_DRIVER_OK    4
#define STATUS_FEATURES_OK  8

/* Feature bits */
#define VIRTIO_GPU_F_VIRGL          0
#define VIRTIO_GPU_F_EDID           1
#define VIRTIO_GPU_F_RESOURCE_BLOB  3
#define VIRTIO_GPU_F_CONTEXT_INIT   4
#define VIRTIO_F_VERSION_1          32

/* struct virtio_gpu_config */
#define CONFIG_NUM_CAPSETS  12

/* Split virtqueue */
#define VIRTQ_DESC_F_NEXT             1
#define VIRTQ_DESC_F_WRITE            2
#define VIRTQ_AVAIL_F_NO_INTERRUPT    1
#define CONTROL_QUEUE_INDEX           0
#define CONTROL_QUEUE_MSIX_ENTRY      0
#define CONTROL_QUEUE_PREFERRED_SIZE  64
#define CONTROL_QUEUE_CHAIN_MAX       3
#define COMMAND_TIMEOUT_ATTEMPTS      20000000ULL
#define RESET_TIMEOUT_ATTEMPTS        1000000

/* Control queue commands and responses (virtio spec 5.7.6.7) */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO         0x0100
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
typedef struct __attribute__((packed)) { uint64_t addr; uint32_t len; uint16_t flags, next; } virtq_desc_t;
typedef struct __attribute__((packed)) { uint16_t flags, idx; uint16_t ring[]; } virtq_avail_t;
typedef struct __attribute__((packed)) { uint32_t id, len; } virtq_used_elem_t;
typedef struct __attribute__((packed)) { uint16_t flags, idx; virtq_used_elem_t ring[]; } virtq_used_t;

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

typedef struct { uint64_t physical_address; uint32_t length; int device_writable; } queue_buffer_t;

/* Driver state */
static int device_active;
static int device_failed;
static int transport_modern;
static uint64_t negotiated_features;

static volatile uint8_t *common_configuration;
static volatile uint8_t *notify_region;
static volatile uint8_t *device_configuration;
static uint32_t notify_offset_multiplier;
static uint16_t legacy_io_base;
static device_t *gpu_virtio_device;
static uint64_t host_visible_physical;
static uint64_t host_visible_size;

/* With an MSI-X vector on the control queue, commands sleep until the device interrupt instead of polling. */
static int msix_vector_attached;
static int interrupt_driven;
static wait_queue_t command_wait_queue = WAIT_QUEUE_INITIALIZER;
static sleep_lock_t command_lock = SLEEP_LOCK_INITIALIZER;

static virtq_desc_t           *queue_descriptors;
static virtq_avail_t          *queue_available;
static volatile virtq_used_t  *queue_used;
static uint16_t queue_size;
static uint16_t queue_notify_offset;
static uint16_t queue_next_available;
static uint16_t queue_last_used;

static uint8_t *command_page;
static uint8_t *response_page;
static uint64_t command_physical;
static uint64_t response_physical;

static virtio_gpu_capset_t capsets[VIRTIO_GPU_MAX_CAPSETS];
static int capset_total;
static virtio_gpu_display_t display_info;
static uint32_t next_resource_id = VIRTIO_GPU_FIRST_FREE_RESOURCE_ID;
static uint64_t last_fence_id;
static uint64_t completed_fence_id;

static inline void memory_barrier(void) { __asm__ volatile("mfence" ::: "memory"); }

static void memory_zero(void *destination, uint64_t length) {
    uint8_t *bytes = (uint8_t *)destination;
    for (uint64_t index = 0; index < length; index++) bytes[index] = 0;
}

static int feature_negotiated(int bit) { return (int)((negotiated_features >> bit) & 1); }

/* ── Transport register access ──────────────────────────────────────────── */

static void common_write8(uint32_t offset, uint8_t value)   { memory_barrier(); common_configuration[offset] = value; memory_barrier(); }
static void common_write16(uint32_t offset, uint16_t value) { memory_barrier(); *(volatile uint16_t *)(common_configuration + offset) = value; memory_barrier(); }
static void common_write32(uint32_t offset, uint32_t value) { memory_barrier(); *(volatile uint32_t *)(common_configuration + offset) = value; memory_barrier(); }
static uint8_t  common_read8(uint32_t offset)  { memory_barrier(); return common_configuration[offset]; }
static uint16_t common_read16(uint32_t offset) { memory_barrier(); return *(volatile uint16_t *)(common_configuration + offset); }
static uint32_t common_read32(uint32_t offset) { memory_barrier(); return *(volatile uint32_t *)(common_configuration + offset); }

static void common_write64(uint32_t offset, uint64_t value) {
    common_write32(offset, (uint32_t)value);
    common_write32(offset + 4, (uint32_t)(value >> 32));
}

static uint8_t status_read(void) {
    return transport_modern ? common_read8(COMMON_DEVICE_STATUS) : port_read8((uint16_t)(legacy_io_base + LEGACY_DEVICE_STATUS));
}

static void status_write(uint8_t status) {
    if (transport_modern) common_write8(COMMON_DEVICE_STATUS, status);
    else port_write8((uint16_t)(legacy_io_base + LEGACY_DEVICE_STATUS), status);
}

static uint32_t device_configuration_read32(uint32_t offset) {
    if (!transport_modern) return port_read32((uint16_t)(legacy_io_base + LEGACY_DEVICE_CONFIG + offset));
    if (!device_configuration) return 0;
    memory_barrier();
    return *(volatile uint32_t *)(device_configuration + offset);
}

/* ── PCI discovery ──────────────────────────────────────────────────────── */

static volatile uint8_t *capability_region_map(const pci_device_t *device, uint8_t capability) {
    uint8_t bar_index = pci_configuration_read8(device, (uint8_t)(capability + CAPABILITY_BAR_OFFSET));
    uint32_t region_offset = pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_REGION_OFFSET));
    uint32_t region_length = pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_LENGTH_OFFSET));
    pci_bar_t bar;
    if (bar_index >= PCI_BAR_COUNT || !pci_read_bar(device, bar_index, &bar) || bar.is_io_space) return NULL;
    return (volatile uint8_t *)vmm_map_mmio(bar.address + region_offset, region_length);
}

/* The region stays unmapped in the kernel: only userspace maps blobs placed in it. */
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

static int modern_capabilities_map(const pci_device_t *device) {
    for (uint8_t capability = pci_find_capability(device, PCI_CAPABILITY_VENDOR, 0); capability;
         capability = pci_find_capability(device, PCI_CAPABILITY_VENDOR, capability)) {
        uint8_t type = pci_configuration_read8(device, (uint8_t)(capability + CAPABILITY_TYPE_OFFSET));
        if (type == VIRTIO_PCI_CAP_COMMON_CFG && !common_configuration) {
            common_configuration = capability_region_map(device, capability);
        } else if (type == VIRTIO_PCI_CAP_NOTIFY_CFG && !notify_region) {
            notify_region = capability_region_map(device, capability);
            notify_offset_multiplier = pci_configuration_read32(device, (uint8_t)(capability + CAPABILITY_NOTIFY_MULTIPLIER_OFFSET));
        } else if (type == VIRTIO_PCI_CAP_DEVICE_CFG && !device_configuration) {
            device_configuration = capability_region_map(device, capability);
        } else if (type == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG &&
                   pci_configuration_read8(device, (uint8_t)(capability + CAPABILITY_ID_OFFSET)) == VIRTIO_GPU_SHM_ID_HOST_VISIBLE) {
            host_visible_region_find(device, capability);
        }
    }
    return common_configuration && notify_region;
}

static int legacy_io_base_find(const pci_device_t *device) {
    for (int bar_index = 0; bar_index < PCI_BAR_COUNT; bar_index++) {
        pci_bar_t bar;
        if (pci_read_bar(device, bar_index, &bar) && bar.is_io_space) {
            legacy_io_base = (uint16_t)bar.address;
            return 1;
        }
    }
    return 0;
}

/* ── Feature negotiation ────────────────────────────────────────────────── */

static uint64_t wanted_features(uint64_t offered) {
    uint64_t wanted = (1ULL << VIRTIO_GPU_F_VIRGL) | (1ULL << VIRTIO_GPU_F_EDID) |
                      (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB) | (1ULL << VIRTIO_GPU_F_CONTEXT_INIT);
    if (transport_modern) wanted |= 1ULL << VIRTIO_F_VERSION_1;
    return offered & wanted;
}

static int features_negotiate(void) {
    if (!transport_modern) {
        negotiated_features = wanted_features(port_read32((uint16_t)(legacy_io_base + LEGACY_DEVICE_FEATURES)));
        port_write32((uint16_t)(legacy_io_base + LEGACY_DRIVER_FEATURES), (uint32_t)negotiated_features);
        return 1;
    }
    common_write32(COMMON_DEVICE_FEATURE_SELECT, 0);
    uint64_t offered = common_read32(COMMON_DEVICE_FEATURE);
    common_write32(COMMON_DEVICE_FEATURE_SELECT, 1);
    offered |= (uint64_t)common_read32(COMMON_DEVICE_FEATURE) << 32;
    negotiated_features = wanted_features(offered);
    common_write32(COMMON_DRIVER_FEATURE_SELECT, 0);
    common_write32(COMMON_DRIVER_FEATURE, (uint32_t)negotiated_features);
    common_write32(COMMON_DRIVER_FEATURE_SELECT, 1);
    common_write32(COMMON_DRIVER_FEATURE, (uint32_t)(negotiated_features >> 32));
    status_write(STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK);
    return (status_read() & STATUS_FEATURES_OK) != 0;
}

static int device_reset(void) {
    status_write(0);
    for (int attempt = 0; attempt < RESET_TIMEOUT_ATTEMPTS; attempt++) {
        if (status_read() == 0) return 1;
        __asm__ volatile("pause");
    }
    return 0;
}

/* ── Control queue ──────────────────────────────────────────────────────── */

static uint64_t align_up(uint64_t value, uint64_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

/* Uses the legacy layout (used ring on its own page) for both transports. */
static int control_queue_allocate(uint16_t size) {
    uint64_t used_offset = align_up(sizeof(virtq_desc_t) * size + sizeof(virtq_avail_t) + sizeof(uint16_t) * (size + 1u),
                                    MEMORY_PAGE_SIZE);
    uint64_t total = align_up(used_offset + sizeof(virtq_used_t) + sizeof(virtq_used_elem_t) * size + sizeof(uint16_t),
                              MEMORY_PAGE_SIZE);
    void *physical = pmm_alloc_contiguous(total / MEMORY_PAGE_SIZE);
    if (!physical) return 0;
    uint8_t *memory = (uint8_t *)phys_to_virt((uint64_t)physical);
    memory_zero(memory, total);
    queue_size = size;
    queue_descriptors = (virtq_desc_t *)memory;
    queue_available = (virtq_avail_t *)(memory + sizeof(virtq_desc_t) * size);
    queue_used = (volatile virtq_used_t *)(memory + used_offset);
    queue_available->flags = VIRTQ_AVAIL_F_NO_INTERRUPT;
    return 1;
}

static int control_queue_setup(void) {
    if (!transport_modern) {
        port_write16((uint16_t)(legacy_io_base + LEGACY_QUEUE_SELECT), CONTROL_QUEUE_INDEX);
        uint16_t size = port_read16((uint16_t)(legacy_io_base + LEGACY_QUEUE_SIZE));
        if (!size || !control_queue_allocate(size)) return 0;
        port_write32((uint16_t)(legacy_io_base + LEGACY_QUEUE_ADDRESS),
                     (uint32_t)(virt_to_phys(queue_descriptors) / MEMORY_PAGE_SIZE));
        return 1;
    }
    common_write16(COMMON_QUEUE_SELECT, CONTROL_QUEUE_INDEX);
    uint16_t size = common_read16(COMMON_QUEUE_SIZE);
    if (!size) return 0;
    if (size > CONTROL_QUEUE_PREFERRED_SIZE) size = CONTROL_QUEUE_PREFERRED_SIZE;
    if (!control_queue_allocate(size)) return 0;
    queue_notify_offset = common_read16(COMMON_QUEUE_NOTIFY_OFFSET);
    common_write16(COMMON_QUEUE_SIZE, size);
    common_write16(COMMON_MSIX_CONFIG, VIRTIO_MSI_NO_VECTOR);
    common_write16(COMMON_QUEUE_MSIX_VECTOR, msix_vector_attached ? CONTROL_QUEUE_MSIX_ENTRY : VIRTIO_MSI_NO_VECTOR);
    interrupt_driven = msix_vector_attached && common_read16(COMMON_QUEUE_MSIX_VECTOR) == CONTROL_QUEUE_MSIX_ENTRY;
    if (interrupt_driven) queue_available->flags = 0;
    common_write64(COMMON_QUEUE_DESCRIPTOR, virt_to_phys(queue_descriptors));
    common_write64(COMMON_QUEUE_DRIVER, virt_to_phys(queue_available));
    common_write64(COMMON_QUEUE_DEVICE, virt_to_phys((void *)queue_used));
    common_write16(COMMON_QUEUE_ENABLE, 1);
    return 1;
}

static void control_queue_notify(void) {
    if (transport_modern) {
        volatile uint16_t *doorbell = (volatile uint16_t *)(notify_region + (uint32_t)queue_notify_offset * notify_offset_multiplier);
        memory_barrier();
        *doorbell = CONTROL_QUEUE_INDEX;
        memory_barrier();
    } else {
        port_write16((uint16_t)(legacy_io_base + LEGACY_QUEUE_NOTIFY), CONTROL_QUEUE_INDEX);
    }
}

static void control_queue_interrupt(void *context) {
    (void)context;
    wait_queue_wake_all(&command_wait_queue);
}

/* Sleeping needs the queue interrupt and a running scheduler; early boot and the legacy transport poll instead. */
static int sleeping_allowed(void) { return interrupt_driven && sched_current(); }

static int control_queue_has_completion(void *context) {
    (void)context;
    memory_barrier();
    return queue_used->idx != queue_last_used;
}

/* Bounded polling is left only for boot (before the scheduler) and devices without MSI-X; see docs/drivers/graphics.md. */
static int control_queue_wait(void) {
    if (sleeping_allowed()) {
        wait_queue_wait(&command_wait_queue, control_queue_has_completion, NULL);
        queue_last_used = queue_used->idx;
        return 1;
    }
    for (uint64_t attempt = 0; attempt < COMMAND_TIMEOUT_ATTEMPTS; attempt++) {
        memory_barrier();
        if (queue_used->idx != queue_last_used) {
            queue_last_used = queue_used->idx;
            return 1;
        }
        __asm__ volatile("pause");
    }
    device_failed = 1;
    serial_puts("[VGPU] command timeout, device disabled.\n");
    return 0;
}

static int control_queue_submit(const queue_buffer_t *buffers, int count) {
    if (device_failed || count > CONTROL_QUEUE_CHAIN_MAX) return 0;
    for (int index = 0; index < count; index++) {
        queue_descriptors[index].addr = buffers[index].physical_address;
        queue_descriptors[index].len = buffers[index].length;
        queue_descriptors[index].flags = (uint16_t)((buffers[index].device_writable ? VIRTQ_DESC_F_WRITE : 0) |
                                                    (index + 1 < count ? VIRTQ_DESC_F_NEXT : 0));
        queue_descriptors[index].next = (uint16_t)(index + 1);
    }
    queue_available->ring[queue_next_available % queue_size] = 0;
    memory_barrier();
    queue_available->idx = ++queue_next_available;
    memory_barrier();
    control_queue_notify();
    return control_queue_wait();
}

/* ── Commands: one in flight at a time; command_begin takes command_lock and command_end releases it ── */

/* The kernel lock is dropped while a command sleeps (docs/scheduler.md), so the command page needs its own lock. */
static void *command_begin(uint32_t type, uint32_t length) {
    sleep_lock_acquire(&command_lock);
    memory_zero(command_page, length);
    ((virtio_gpu_ctrl_hdr_t *)command_page)->type = type;
    return command_page;
}

static int command_end(int result) {
    sleep_lock_release(&command_lock);
    return result;
}

static int command_execute_chain(queue_buffer_t *chain, int count, uint32_t expected_response) {
    virtio_gpu_ctrl_hdr_t *response = (virtio_gpu_ctrl_hdr_t *)phys_to_virt(chain[count - 1].physical_address);
    response->type = 0;
    if (!control_queue_submit(chain, count)) return 0;
    return response->type == expected_response;
}

static int command_execute(uint32_t length, uint32_t response_length, uint32_t expected_response) {
    queue_buffer_t chain[2] = {
        { command_physical, length, 0 },
        { response_physical, response_length, 1 },
    };
    return command_execute_chain(chain, 2, expected_response);
}

static int command_finish(uint32_t length) {
    return command_end(command_execute(length, sizeof(virtio_gpu_ctrl_hdr_t), VIRTIO_GPU_RESP_OK_NODATA));
}

static void command_fence(uint32_t context_id, uint64_t *fence_id) {
    virtio_gpu_ctrl_hdr_t *header = (virtio_gpu_ctrl_hdr_t *)command_page;
    header->flags |= VIRTIO_GPU_FLAG_FENCE;
    header->fence_id = ++last_fence_id;
    header->ctx_id = context_id;
    if (fence_id) *fence_id = header->fence_id;
}

/* The device answers a fenced command only after the fence signalled. */
static int command_finish_fenced(uint32_t length) {
    uint64_t fence_id = ((virtio_gpu_ctrl_hdr_t *)command_page)->fence_id;
    int result = command_execute(length, sizeof(virtio_gpu_ctrl_hdr_t), VIRTIO_GPU_RESP_OK_NODATA);
    if (result) completed_fence_id = fence_id;
    return command_end(result);
}

/* ── Device queries at init ─────────────────────────────────────────────── */

static void capsets_query(void) {
    uint32_t count = device_configuration_read32(CONFIG_NUM_CAPSETS);
    if (count > VIRTIO_GPU_MAX_CAPSETS) count = VIRTIO_GPU_MAX_CAPSETS;
    for (uint32_t index = 0; index < count; index++) {
        virtio_gpu_get_capset_info_t *command = command_begin(VIRTIO_GPU_CMD_GET_CAPSET_INFO, sizeof(*command));
        command->capset_index = index;
        int result = command_execute(sizeof(*command), sizeof(virtio_gpu_resp_capset_info_t), VIRTIO_GPU_RESP_OK_CAPSET_INFO);
        if (result) {
            virtio_gpu_resp_capset_info_t *response = (virtio_gpu_resp_capset_info_t *)response_page;
            capsets[capset_total].id = response->capset_id;
            capsets[capset_total].max_version = response->capset_max_version;
            capsets[capset_total].max_size = response->capset_max_size;
            capset_total++;
        }
        command_end(result);
    }
}

static void display_query(void) {
    display_info.width = (uint32_t)fb_get_width();
    display_info.height = (uint32_t)fb_get_height();
    command_begin(VIRTIO_GPU_CMD_GET_DISPLAY_INFO, sizeof(virtio_gpu_ctrl_hdr_t));
    if (command_execute(sizeof(virtio_gpu_ctrl_hdr_t), sizeof(virtio_gpu_resp_display_info_t), VIRTIO_GPU_RESP_OK_DISPLAY_INFO)) {
        virtio_gpu_resp_display_info_t *response = (virtio_gpu_resp_display_info_t *)response_page;
        if (response->pmodes[0].enabled && response->pmodes[0].r.width && response->pmodes[0].r.height) {
            display_info.width = response->pmodes[0].r.width;
            display_info.height = response->pmodes[0].r.height;
        }
    }
    command_end(1);
    if (!feature_negotiated(VIRTIO_GPU_F_EDID)) return;
    virtio_gpu_get_edid_t *command = command_begin(VIRTIO_GPU_CMD_GET_EDID, sizeof(*command));
    if (command_execute(sizeof(*command), sizeof(virtio_gpu_resp_edid_t), VIRTIO_GPU_RESP_OK_EDID)) {
        virtio_gpu_resp_edid_t *response = (virtio_gpu_resp_edid_t *)response_page;
        display_info.width_millimeters = response->edid[EDID_WIDTH_CENTIMETERS_OFFSET] * MILLIMETERS_PER_CENTIMETER;
        display_info.height_millimeters = response->edid[EDID_HEIGHT_CENTIMETERS_OFFSET] * MILLIMETERS_PER_CENTIMETER;
    }
    command_end(1);
}

/* Shows the firmware framebuffer through resource 1; the resource is pitch/4 wide so host strides match. */
static int firmware_scanout_setup(void) {
    uint32_t width = (uint32_t)fb_get_width();
    uint32_t height = (uint32_t)fb_get_height();
    uint32_t pitch = (uint32_t)fb_get_pitch();
    virtio_gpu_rectangle_t visible = { 0, 0, width, height };
    virtio_gpu_memory_run_t framebuffer_run = {
        virt_to_phys(fb_get_base()), align_up((uint64_t)pitch * height, MEMORY_PAGE_SIZE) / MEMORY_PAGE_SIZE, 0,
    };
    virtio_gpu_memory_runs_t framebuffer_memory = { &framebuffer_run, 1 };
    return virtio_gpu_resource_create_2d(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, pitch / 4, height) &&
           virtio_gpu_resource_attach_backing(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &framebuffer_memory) &&
           virtio_gpu_set_scanout(0, VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &visible) &&
           virtio_gpu_transfer_to_host_2d(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &visible, 0) &&
           virtio_gpu_resource_flush(VIRTIO_GPU_FIRMWARE_RESOURCE_ID, &visible);
}

static int transport_start(const pci_device_t *device) {
    if (modern_capabilities_map(device)) {
        transport_modern = 1;
        serial_puts("[VGPU] Modern transport.\n");
    } else if (legacy_io_base_find(device)) {
        serial_puts("[VGPU] Legacy transport.\n");
    } else {
        serial_puts("[VGPU] No usable transport.\n");
        return 0;
    }
    if (!device_reset()) { serial_puts("[VGPU] Reset failed.\n"); return 0; }
    status_write(STATUS_ACKNOWLEDGE | STATUS_DRIVER);
    if (!features_negotiate()) { serial_puts("[VGPU] Features rejected.\n"); return 0; }
    msix_vector_attached = transport_modern && pci_msix_table_size(device) &&
                           pci_attach_interrupt(device, control_queue_interrupt, NULL) >= 0;
    if (!control_queue_setup()) { serial_puts("[VGPU] Control queue setup failed.\n"); return 0; }
    status_write((uint8_t)(status_read() | STATUS_DRIVER_OK));
    return 1;
}

static int virtio_gpu_start(const pci_device_t *device) {
    pci_enable(device, PCI_COMMAND_IO_SPACE | PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!transport_start(device)) return 0;

    void *pages = pmm_alloc_contiguous(2);
    if (!pages) { serial_puts("[VGPU] Out of memory.\n"); return 0; }
    command_physical = (uint64_t)pages;
    response_physical = command_physical + MEMORY_PAGE_SIZE;
    command_page = (uint8_t *)phys_to_virt(command_physical);
    response_page = (uint8_t *)phys_to_virt(response_physical);

    if (feature_negotiated(VIRTIO_GPU_F_VIRGL)) capsets_query();
    display_query();
    if (!firmware_scanout_setup()) { serial_puts("[VGPU] Firmware scanout setup failed.\n"); return 0; }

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
    if (interrupt_driven) serial_puts("[VGPU] control queue completes through MSI-X\n");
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

int virtio_gpu_active(void) { return device_active && !device_failed; }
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
uint64_t virtio_gpu_completed_fence(void) { return completed_fence_id; }
uint32_t virtio_gpu_resource_id_allocate(void) { return next_resource_id++; }

int virtio_gpu_capset_info(int index, virtio_gpu_capset_t *capset) {
    if (index < 0 || index >= capset_total) return 0;
    *capset = capsets[index];
    return 1;
}

/* The response holds the whole capset and can exceed one page, so it gets its own contiguous buffer. */
int virtio_gpu_capset_read(uint32_t capset_id, uint32_t version, void *destination, uint32_t size) {
    int index = 0;
    while (index < capset_total && capsets[index].id != capset_id) index++;
    if (index == capset_total) return 0;
    if (size > capsets[index].max_size) size = capsets[index].max_size;
    uint64_t response_length = sizeof(virtio_gpu_ctrl_hdr_t) + capsets[index].max_size;
    uint64_t page_count = align_up(response_length, MEMORY_PAGE_SIZE) / MEMORY_PAGE_SIZE;
    void *response_buffer = pmm_alloc_contiguous(page_count);
    if (!response_buffer) return 0;
    virtio_gpu_get_capset_t *command = command_begin(VIRTIO_GPU_CMD_GET_CAPSET, sizeof(*command));
    command->capset_id = capset_id;
    command->capset_version = version;
    queue_buffer_t chain[2] = {
        { command_physical, sizeof(*command), 0 },
        { (uint64_t)response_buffer, (uint32_t)response_length, 1 },
    };
    int result = command_execute_chain(chain, 2, VIRTIO_GPU_RESP_OK_CAPSET);
    if (result) {
        const uint8_t *data = (const uint8_t *)phys_to_virt((uint64_t)response_buffer) + sizeof(virtio_gpu_ctrl_hdr_t);
        uint8_t *output = (uint8_t *)destination;
        for (uint32_t index = 0; index < size; index++) output[index] = data[index];
    }
    command_end(result);
    pmm_free_contiguous(response_buffer, page_count);
    return result;
}

/* ── Resources ──────────────────────────────────────────────────────────── */

int virtio_gpu_resource_create_2d(uint32_t resource_id, uint32_t format, uint32_t width, uint32_t height) {
    virtio_gpu_resource_create_2d_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_CREATE_2D, sizeof(*command));
    command->resource_id = resource_id;
    command->format = format;
    command->width = width;
    command->height = height;
    return command_finish(sizeof(*command));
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
    return command_finish(sizeof(*command));
}

/* The memory-entry table travels in its own buffer between command and response, as in Linux virtio_gpu_object_attach. */
static int command_finish_with_entries(uint32_t length, const virtio_gpu_memory_runs_t *memory) {
    uint64_t table_bytes = (uint64_t)memory->run_count * sizeof(virtio_gpu_mem_entry_t);
    uint64_t table_pages = (table_bytes + MEMORY_PAGE_SIZE - 1) / MEMORY_PAGE_SIZE;
    void *table = table_pages ? pmm_alloc_contiguous(table_pages) : NULL;
    if (table_pages && !table) return command_end(0);
    virtio_gpu_mem_entry_t *entries = table ? (virtio_gpu_mem_entry_t *)phys_to_virt((uint64_t)table) : NULL;
    for (uint32_t index = 0; index < memory->run_count; index++) {
        entries[index].addr = memory->runs[index].physical_address;
        entries[index].length = (uint32_t)(memory->runs[index].page_count * MEMORY_PAGE_SIZE);
        entries[index].padding = 0;
    }
    queue_buffer_t chain[3];
    int count = 0;
    chain[count++] = (queue_buffer_t){ command_physical, length, 0 };
    if (table) chain[count++] = (queue_buffer_t){ (uint64_t)table, (uint32_t)table_bytes, 0 };
    chain[count++] = (queue_buffer_t){ response_physical, sizeof(virtio_gpu_ctrl_hdr_t), 1 };
    int result = command_execute_chain(chain, count, VIRTIO_GPU_RESP_OK_NODATA);
    if (table) pmm_free_contiguous(table, table_pages);
    return command_end(result);
}

int virtio_gpu_resource_attach_backing(uint32_t resource_id, const virtio_gpu_memory_runs_t *memory) {
    virtio_gpu_resource_attach_backing_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, sizeof(*command));
    command->resource_id = resource_id;
    command->nr_entries = memory->run_count;
    return command_finish_with_entries(sizeof(*command), memory);
}

int virtio_gpu_resource_unref(uint32_t resource_id) {
    virtio_gpu_resource_command_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_UNREF, sizeof(*command));
    command->resource_id = resource_id;
    return command_finish(sizeof(*command));
}

int virtio_gpu_set_scanout(uint32_t scanout_id, uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle) {
    virtio_gpu_set_scanout_t *command = command_begin(VIRTIO_GPU_CMD_SET_SCANOUT, sizeof(*command));
    command->r = *rectangle;
    command->scanout_id = scanout_id;
    command->resource_id = resource_id;
    return command_finish(sizeof(*command));
}

int virtio_gpu_transfer_to_host_2d(uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle, uint64_t offset) {
    virtio_gpu_transfer_to_host_2d_t *command = command_begin(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D, sizeof(*command));
    command->r = *rectangle;
    command->offset = offset;
    command->resource_id = resource_id;
    return command_finish(sizeof(*command));
}

int virtio_gpu_resource_flush(uint32_t resource_id, const virtio_gpu_rectangle_t *rectangle) {
    virtio_gpu_resource_flush_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_FLUSH, sizeof(*command));
    command->r = *rectangle;
    command->resource_id = resource_id;
    return command_finish(sizeof(*command));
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
    return command_finish(sizeof(*command));
}

int virtio_gpu_context_destroy(uint32_t context_id) {
    virtio_gpu_ctrl_hdr_t *command = command_begin(VIRTIO_GPU_CMD_CTX_DESTROY, sizeof(*command));
    command->ctx_id = context_id;
    return command_finish(sizeof(*command));
}

static int context_resource_command(uint32_t type, uint32_t context_id, uint32_t resource_id) {
    virtio_gpu_resource_command_t *command = command_begin(type, sizeof(*command));
    command->hdr.ctx_id = context_id;
    command->resource_id = resource_id;
    return command_finish(sizeof(*command));
}

int virtio_gpu_context_attach_resource(uint32_t context_id, uint32_t resource_id) {
    return context_resource_command(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, context_id, resource_id);
}

int virtio_gpu_context_detach_resource(uint32_t context_id, uint32_t resource_id) {
    return context_resource_command(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, context_id, resource_id);
}

static int transfer_3d(uint32_t type, const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id) {
    virtio_gpu_transfer_host_3d_t *command = command_begin(type, sizeof(*command));
    command_fence(transfer->context_id, fence_id);
    command->box = transfer->box;
    command->offset = transfer->offset;
    command->resource_id = transfer->resource_id;
    command->level = transfer->level;
    command->stride = transfer->stride;
    command->layer_stride = transfer->layer_stride;
    return command_finish_fenced(sizeof(*command));
}

int virtio_gpu_transfer_to_host_3d(const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id) {
    return transfer_3d(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, transfer, fence_id);
}

int virtio_gpu_transfer_from_host_3d(const virtio_gpu_transfer_3d_t *transfer, uint64_t *fence_id) {
    return transfer_3d(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D, transfer, fence_id);
}

/* ring_index < 0 means the context's default ring. */
int virtio_gpu_submit_3d(uint32_t context_id, int ring_index, uint64_t commands_physical, uint32_t size,
                         uint64_t *fence_id) {
    virtio_gpu_cmd_submit_t *command = command_begin(VIRTIO_GPU_CMD_SUBMIT_3D, sizeof(*command));
    command_fence(context_id, fence_id);
    if (ring_index >= 0) {
        command->hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
        command->hdr.ring_idx = (uint8_t)ring_index;
    }
    command->size = size;
    queue_buffer_t chain[3] = {
        { command_physical, sizeof(*command), 0 },
        { commands_physical, size, 0 },
        { response_physical, sizeof(virtio_gpu_ctrl_hdr_t), 1 },
    };
    int chain_length = 3;
    if (size == 0) {    /* fence-only submit: like Linux, send no data buffer, since QEMU rejects zero-sized descriptors */
        chain[1] = chain[2];
        chain_length = 2;
    }
    uint64_t submitted_fence = command->hdr.fence_id;
    int result = command_execute_chain(chain, chain_length, VIRTIO_GPU_RESP_OK_NODATA);
    if (result) completed_fence_id = submitted_fence;
    return command_end(result);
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
    return command_finish_with_entries(sizeof(*command), &blob->guest_memory);
}

int virtio_gpu_resource_map_blob(uint32_t resource_id, uint64_t offset) {
    virtio_gpu_resource_map_blob_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB, sizeof(*command));
    command->resource_id = resource_id;
    command->offset = offset;
    return command_end(command_execute(sizeof(*command), sizeof(virtio_gpu_resp_map_info_t), VIRTIO_GPU_RESP_OK_MAP_INFO));
}

int virtio_gpu_resource_unmap_blob(uint32_t resource_id) {
    virtio_gpu_resource_command_t *command = command_begin(VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB, sizeof(*command));
    command->resource_id = resource_id;
    return command_finish(sizeof(*command));
}
