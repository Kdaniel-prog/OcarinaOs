/* kernel/hal/bus/virtio.c — modern virtio-pci transport (virtio 1.x) and split virtqueues, shared by the virtio drivers. */
#include "virtio.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/poll.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define VIRTIO_CAPABILITY_TYPE_OFFSET     3
#define VIRTIO_CAPABILITY_BAR_OFFSET      4
#define VIRTIO_CAPABILITY_REGION_OFFSET   8
#define VIRTIO_CAPABILITY_LENGTH_OFFSET   12
#define VIRTIO_CAPABILITY_NOTIFY_MULTIPLIER_OFFSET 16
#define VIRTIO_CAPABILITY_COMMON          1
#define VIRTIO_CAPABILITY_NOTIFY          2
#define VIRTIO_CAPABILITY_ISR             3
#define VIRTIO_CAPABILITY_DEVICE          4
#define VIRTIO_BAR_COUNT                  6

#define VIRTIO_COMMON_DEVICE_FEATURE        0x04
#define VIRTIO_COMMON_DRIVER_FEATURE_SELECT 0x08
#define VIRTIO_COMMON_DRIVER_FEATURE        0x0C
#define VIRTIO_COMMON_CONFIG_MSIX_VECTOR    0x10
#define VIRTIO_COMMON_QUEUE_SELECT          0x16
#define VIRTIO_COMMON_QUEUE_SIZE            0x18
#define VIRTIO_COMMON_QUEUE_MSIX_VECTOR     0x1A
#define VIRTIO_COMMON_QUEUE_ENABLE          0x1C
#define VIRTIO_COMMON_QUEUE_NOTIFY_OFFSET   0x1E
#define VIRTIO_COMMON_QUEUE_DESCRIPTOR      0x20
#define VIRTIO_COMMON_QUEUE_DRIVER          0x28
#define VIRTIO_COMMON_QUEUE_DEVICE          0x30

#define VIRTIO_STATUS_DRIVER              2
#define VIRTIO_STATUS_DRIVER_OK           4
#define VIRTIO_STATUS_FEATURES_OK         8
#define VIRTIO_STATUS_FAILED              128
#define VIRTIO_FEATURE_VERSION_1          (1u << 0)   /* feature bit 32 = bit 0 of feature word 1 */
#define VIRTIO_MSIX_NO_VECTOR             0xFFFF
#define VIRTIO_MSIX_QUEUE_VECTOR          0
#define VIRTIO_MSIX_CONFIGURATION_VECTOR  1
#define VIRTIO_ISR_CONFIGURATION          2
#define VIRTQUEUE_USED_ALIGNMENT          4
#define VIRTIO_PAGE_SIZE                  4096
#define VIRTIO_RESET_TIMEOUT_MICROSECONDS 1000000
#define VIRTIO_RESET_TIMEOUT_MILLISECONDS 1000

static uint8_t common_read8(virtio_device_t *device, uint32_t offset) { return device->common[offset]; }
static uint16_t common_read16(virtio_device_t *device, uint32_t offset) { return *(volatile uint16_t *)(device->common + offset); }
static uint32_t common_read32(virtio_device_t *device, uint32_t offset) { return *(volatile uint32_t *)(device->common + offset); }
static void common_write8(virtio_device_t *device, uint32_t offset, uint8_t value) { device->common[offset] = value; }
static void common_write16(virtio_device_t *device, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(device->common + offset) = value; }
static void common_write32(virtio_device_t *device, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(device->common + offset) = value; }
static void common_write64(virtio_device_t *device, uint32_t offset, uint64_t value) {
    common_write32(device, offset, (uint32_t)value);
    common_write32(device, offset + 4, (uint32_t)(value >> 32));
}

static int virtio_capability_type_known(uint8_t type) {
    return type == VIRTIO_CAPABILITY_COMMON || type == VIRTIO_CAPABILITY_NOTIFY || type == VIRTIO_CAPABILITY_ISR ||
           type == VIRTIO_CAPABILITY_DEVICE;
}

uint64_t virtio_pci_common_configuration_address(const pci_device_t *pci_device) {
    for (uint8_t capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, 0); capability;
         capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, capability)) {
        if (pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_TYPE_OFFSET)) != VIRTIO_CAPABILITY_COMMON) continue;
        uint8_t bar_index = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_BAR_OFFSET));
        uint64_t bar_address = bar_index < VIRTIO_BAR_COUNT ? pci_bar_address(pci_device, bar_index) : 0;
        if (bar_address) return bar_address + pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_REGION_OFFSET));
    }
    return 0;
}

int virtio_transport_map_regions(const pci_device_t *pci_device, virtio_device_t *device) {
    pci_bar_t bars[VIRTIO_BAR_COUNT];
    int bar_read[VIRTIO_BAR_COUNT] = {0};
    device->common = device->notify_base = device->device_configuration = device->isr_status = NULL;
    for (uint8_t capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, 0); capability;
         capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, capability)) {
        uint8_t type = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_TYPE_OFFSET));
        uint8_t bar_index = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_BAR_OFFSET));
        if (bar_index >= VIRTIO_BAR_COUNT || !virtio_capability_type_known(type)) continue;
        if (!bar_read[bar_index]) bar_read[bar_index] = pci_read_bar(pci_device, bar_index, &bars[bar_index]) ? 1 : -1;
        if (bar_read[bar_index] < 0 || bars[bar_index].is_io_space) continue;
        uint32_t region_offset = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_REGION_OFFSET));
        uint32_t region_length = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_LENGTH_OFFSET));
        volatile uint8_t *region = (volatile uint8_t *)vmm_map_mmio(bars[bar_index].address + region_offset, region_length);
        if (!region) continue;
        if (type == VIRTIO_CAPABILITY_COMMON && !device->common) device->common = region;
        if (type == VIRTIO_CAPABILITY_DEVICE && !device->device_configuration) device->device_configuration = region;
        if (type == VIRTIO_CAPABILITY_ISR && !device->isr_status) device->isr_status = region;
        if (type == VIRTIO_CAPABILITY_NOTIFY && !device->notify_base) {
            device->notify_base = region;
            device->notify_multiplier = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_NOTIFY_MULTIPLIER_OFFSET));
        }
    }
    return device->common && device->notify_base && device->device_configuration && device->isr_status;
}

int64_t virtio_transport_negotiate(virtio_device_t *device, uint32_t wanted_features) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, 0);
    if (!POLL_UNTIL(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) == 0, VIRTIO_RESET_TIMEOUT_MICROSECONDS)) return -1;
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE);
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    common_write32(device, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, 1);
    if (!(common_read32(device, VIRTIO_COMMON_DEVICE_FEATURE) & VIRTIO_FEATURE_VERSION_1)) return -1;
    common_write32(device, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, 0);
    uint32_t accepted_features = common_read32(device, VIRTIO_COMMON_DEVICE_FEATURE) & wanted_features;
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, 0);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE, accepted_features);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, 1);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE, VIRTIO_FEATURE_VERSION_1);
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK);
    if (!(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK)) return -1;
    device->features = accepted_features;
    return accepted_features;
}

/* Linux virtio_device_restore: the same features as at probe, then the configuration vector again. */
int virtio_transport_restore(virtio_device_t *device) {
    uint32_t features = device->features;
    if (virtio_transport_negotiate(device, features) != features) return 0;
    uint16_t vector = device->configuration_vector ? VIRTIO_MSIX_CONFIGURATION_VECTOR : VIRTIO_MSIX_NO_VECTOR;
    common_write16(device, VIRTIO_COMMON_CONFIG_MSIX_VECTOR, vector);
    return common_read16(device, VIRTIO_COMMON_CONFIG_MSIX_VECTOR) == vector;
}

int virtio_transport_reset(virtio_device_t *device) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, 0);
    return SLEEP_UNTIL(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) == 0, VIRTIO_RESET_TIMEOUT_MILLISECONDS);
}

/* On a shared INTx line the ISR read both tells whether this device interrupted and deasserts the line. */
static void virtio_transport_interrupt(void *context) {
    virtio_device_t *device = context;
    if (device->interrupt_mode == PCI_INTERRUPT_LEGACY) {
        uint8_t cause = *device->isr_status;
        if (!cause) return;
        if ((cause & VIRTIO_ISR_CONFIGURATION) && device->configuration_handler)
            device->configuration_handler(device->configuration_context);
    }
    device->interrupt_handler(device->interrupt_context);
}

int virtio_transport_attach_interrupt(const pci_device_t *pci_device, virtio_device_t *device,
                                      interrupt_handler_t handler, void *context) {
    device->interrupt_handler = handler;
    device->interrupt_context = context;
    device->interrupt_mode = pci_attach_interrupt(pci_device, virtio_transport_interrupt, device);
    common_write16(device, VIRTIO_COMMON_CONFIG_MSIX_VECTOR, VIRTIO_MSIX_NO_VECTOR);
    return device->interrupt_mode == PCI_INTERRUPT_MSIX || device->interrupt_mode == PCI_INTERRUPT_LEGACY;
}

/* Like Linux virtio_pci: configuration changes get their own MSI-X vector, so queue interrupts never read the ISR. */
int virtio_transport_attach_configuration_interrupt(const pci_device_t *pci_device, virtio_device_t *device,
                                                    interrupt_handler_t handler, void *context) {
    device->configuration_handler = handler;
    device->configuration_context = context;
    if (device->interrupt_mode == PCI_INTERRUPT_LEGACY) return 1;
    if (device->interrupt_mode != PCI_INTERRUPT_MSIX || pci_msix_table_size(pci_device) <= VIRTIO_MSIX_CONFIGURATION_VECTOR)
        return 0;
    int vector = idt_allocate_vector(handler, context);
    if (vector < 0) return 0;
    if (pci_enable_msix(pci_device, VIRTIO_MSIX_CONFIGURATION_VECTOR, (uint8_t)vector) == 0) {
        common_write16(device, VIRTIO_COMMON_CONFIG_MSIX_VECTOR, VIRTIO_MSIX_CONFIGURATION_VECTOR);
        if (common_read16(device, VIRTIO_COMMON_CONFIG_MSIX_VECTOR) == VIRTIO_MSIX_CONFIGURATION_VECTOR) {
            device->configuration_vector = (int16_t)(vector + 1);
            return 1;
        }
    }
    idt_register_handler((uint8_t)vector, NULL, NULL);
    return 0;
}

void virtio_transport_release(const pci_device_t *pci_device, virtio_device_t *device) {
    virtio_transport_set_failed(device);
    if (device->interrupt_handler) pci_detach_interrupt(pci_device, virtio_transport_interrupt, device);
    if (device->configuration_vector) idt_register_handler((uint8_t)(device->configuration_vector - 1), NULL, NULL);
    device->interrupt_handler = NULL;
    device->configuration_handler = NULL;
    device->configuration_vector = 0;
}

static int queue_vector_set(virtio_device_t *device) {
    uint16_t vector = device->interrupt_mode == PCI_INTERRUPT_MSIX ? VIRTIO_MSIX_QUEUE_VECTOR : VIRTIO_MSIX_NO_VECTOR;
    common_write16(device, VIRTIO_COMMON_QUEUE_MSIX_VECTOR, vector);
    return common_read16(device, VIRTIO_COMMON_QUEUE_MSIX_VECTOR) == vector;
}

/* The selected queue's size and ring addresses, then enabled. */
static void queue_program(virtio_device_t *device, const virtqueue_t *queue) {
    uint64_t base = (uint64_t)(uintptr_t)queue->descriptors;
    common_write16(device, VIRTIO_COMMON_QUEUE_SIZE, queue->size);
    common_write64(device, VIRTIO_COMMON_QUEUE_DESCRIPTOR, queue->memory_physical_address);
    common_write64(device, VIRTIO_COMMON_QUEUE_DRIVER, queue->memory_physical_address + ((uint64_t)(uintptr_t)queue->available - base));
    common_write64(device, VIRTIO_COMMON_QUEUE_DEVICE, queue->memory_physical_address + ((uint64_t)(uintptr_t)queue->used - base));
    common_write16(device, VIRTIO_COMMON_QUEUE_ENABLE, 1);
}

/* After virtio_transport_restore: the reset device starts at ring index 0, so both rings start empty there too. */
int virtio_transport_restore_queue(virtio_device_t *device, virtqueue_t *queue) {
    common_write16(device, VIRTIO_COMMON_QUEUE_SELECT, queue->queue_index);
    if (common_read16(device, VIRTIO_COMMON_QUEUE_SIZE) < queue->size || !queue_vector_set(device)) return 0;
    queue->available->index = 0;
    queue->used->index = 0;
    queue->last_used_index = 0;
    queue_program(device, queue);
    return 1;
}

/* One DMA block: descriptor table, available ring, then the used ring at the next 4-byte boundary. */
int virtio_transport_setup_queue(virtio_device_t *device, uint16_t queue_index, uint16_t maximum_size, virtqueue_t *queue) {
    common_write16(device, VIRTIO_COMMON_QUEUE_SELECT, queue_index);
    uint16_t device_size = common_read16(device, VIRTIO_COMMON_QUEUE_SIZE);
    if (!device_size || !queue_vector_set(device)) return 0;

    uint16_t size = device_size < maximum_size ? device_size : maximum_size;
    uint64_t available_offset = (uint64_t)size * sizeof(virtqueue_descriptor_t);
    uint64_t used_offset = (available_offset + sizeof(virtqueue_available_t) + (uint64_t)size * sizeof(uint16_t) + VIRTQUEUE_USED_ALIGNMENT - 1)
                           & ~(uint64_t)(VIRTQUEUE_USED_ALIGNMENT - 1);
    uint64_t total_size = used_offset + sizeof(virtqueue_used_t) + (uint64_t)size * sizeof(virtqueue_used_element_t);
    dma_buffer_t memory;
    uint64_t page_count = (total_size + VIRTIO_PAGE_SIZE - 1) / VIRTIO_PAGE_SIZE;
    if (!dma_allocate(page_count, DMA_LIMIT_64_BIT, &memory)) return 0;

    uint8_t *base = memory.virtual_address;
    queue->descriptors = (volatile virtqueue_descriptor_t *)base;
    queue->available = (volatile virtqueue_available_t *)(base + available_offset);
    queue->used = (volatile virtqueue_used_t *)(base + used_offset);
    queue->size = size;
    queue->queue_index = queue_index;
    queue->last_used_index = 0;
    queue->memory_physical_address = memory.physical_address;
    queue->memory_page_count = page_count;
    queue->available->flags = 0;
    uint16_t notify_offset = common_read16(device, VIRTIO_COMMON_QUEUE_NOTIFY_OFFSET);
    queue->notify_register = (volatile uint16_t *)(device->notify_base + (uint32_t)notify_offset * device->notify_multiplier);
    queue_program(device, queue);
    return 1;
}

void virtio_transport_free_queue(virtqueue_t *queue) {
    if (queue->memory_page_count) dma_free(queue->memory_physical_address, queue->memory_page_count);
    queue->memory_page_count = 0;
}

void virtio_transport_set_driver_ok(virtio_device_t *device) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS,
                  VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);
}

void virtio_transport_set_failed(virtio_device_t *device) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_FAILED);
}

void virtio_transport_queue_make_available(virtqueue_t *queue, uint16_t descriptor_index) {
    queue->available->ring[queue->available->index % queue->size] = descriptor_index;
    dma_memory_barrier();
    queue->available->index = (uint16_t)(queue->available->index + 1);
}

void virtio_transport_queue_notify(virtqueue_t *queue) {
    dma_memory_barrier();
    *queue->notify_register = queue->queue_index;
}

int virtio_transport_queue_next_used(virtqueue_t *queue, uint32_t *descriptor_index, uint32_t *length) {
    if (!virtio_transport_queue_has_used(queue)) return 0;
    dma_memory_barrier();
    volatile virtqueue_used_element_t *element = &queue->used->ring[queue->last_used_index % queue->size];
    *descriptor_index = element->id;
    *length = element->length;
    queue->last_used_index++;
    return 1;
}

/* ── The virtio bus (Linux drivers/virtio/virtio.c and virtio_pci_common.c) ── */

#define ENOMEM                        12
#define VIRTIO_PCI_TRANSITIONAL_NET   0x1000
#define VIRTIO_PCI_TRANSITIONAL_BLOCK 0x1001
#define VIRTIO_PCI_MODERN_DEVICE_BASE 0x1040   /* modern PCI device ID = 0x1040 + virtio device ID */
#define PCI_OFFSET_SUBSYSTEM_VENDOR   0x2C
#define PCI_OFFSET_SUBSYSTEM_ID       0x2E
#define VIRTIO_ID_HEX_DIGITS          8
#define VIRTIO_ATTRIBUTE_HEX_DIGITS   4

typedef struct {
    device_t device;
    uint32_t device_id;
    uint32_t vendor_id;
} virtio_bus_device_t;

static uint32_t next_virtio_index;

static const void *virtio_match(const device_t *device, const device_driver_t *driver) {
    const virtio_bus_device_t *virtio = (const virtio_bus_device_t *)device;
    for (const virtio_device_id_t *entry = driver->identifiers; *entry; entry++)
        if (*entry == virtio->device_id) return entry;
    return NULL;
}

static void modalias(const device_t *device, text_t *text) {
    const virtio_bus_device_t *virtio = (const virtio_bus_device_t *)device;
    text_append(text, "virtio:d");
    text_append_hex(text, virtio->device_id, VIRTIO_ID_HEX_DIGITS, 1);
    text_append(text, "v");
    text_append_hex(text, virtio->vendor_id, VIRTIO_ID_HEX_DIGITS, 1);
}

static void virtio_uevent(const device_t *device, text_t *environment) {
    text_append(environment, "MODALIAS=");
    modalias(device, environment);
    text_append(environment, "\n");
}

static int hex_attribute(text_t *text, uint32_t value) {
    text_append(text, "0x");
    text_append_hex(text, value, VIRTIO_ATTRIBUTE_HEX_DIGITS, 0);
    text_append(text, "\n");
    return 0;
}

static int device_show(void *object, text_t *text) { return hex_attribute(text, ((virtio_bus_device_t *)object)->device_id); }
static int vendor_show(void *object, text_t *text) { return hex_attribute(text, ((virtio_bus_device_t *)object)->vendor_id); }
static int modalias_show(void *object, text_t *text) { modalias(object, text); text_append(text, "\n"); return 0; }

static const device_attribute_t device_attribute = { "device", SYSFS_READ_ONLY, device_show, NULL };
static const device_attribute_t vendor_attribute = { "vendor", SYSFS_READ_ONLY, vendor_show, NULL };
static const device_attribute_t modalias_attribute = { "modalias", SYSFS_READ_ONLY, modalias_show, NULL };
static const device_attribute_t *const virtio_attributes[] = { &device_attribute, &vendor_attribute, &modalias_attribute, NULL };

bus_type_t virtio_bus_type = { .name = "virtio", .match = virtio_match, .uevent = virtio_uevent, .device_attributes = virtio_attributes };

/* Transitional devices carry the virtio ID in the subsystem ID, modern ones in the PCI device ID. */
static int virtio_pci_probe(device_t *pci_function) {
    const pci_device_t *pci = pci_device_of(pci_function);
    virtio_bus_device_t *virtio = kmalloc(sizeof(virtio_bus_device_t));
    if (!virtio) return -ENOMEM;
    memset(virtio, 0, sizeof(virtio_bus_device_t));
    virtio->device_id = pci->device_id >= VIRTIO_PCI_MODERN_DEVICE_BASE ? pci->device_id - VIRTIO_PCI_MODERN_DEVICE_BASE
                                                                        : pci_configuration_read16(pci, PCI_OFFSET_SUBSYSTEM_ID);
    virtio->vendor_id = pci_configuration_read16(pci, PCI_OFFSET_SUBSYSTEM_VENDOR);
    text_t name = TEXT_INITIALIZER(virtio->device.name);
    text_append(&name, "virtio");
    text_append_decimal(&name, next_virtio_index++);
    virtio->device.parent = pci_function;
    virtio->device.bus = &virtio_bus_type;
    pci_function->driver_data = virtio;
    device_add(&virtio->device);
    return 0;
}

/* Only the device types OcarinaOs drives itself; the rest (virtio-rng) stays free for the Linux driver shim. */
static const pci_device_id_t virtio_pci_identifiers[] = {
    PCI_DEVICE_ENTRY(VIRTIO_PCI_VENDOR, VIRTIO_PCI_TRANSITIONAL_NET),
    PCI_DEVICE_ENTRY(VIRTIO_PCI_VENDOR, VIRTIO_PCI_MODERN_DEVICE_BASE + VIRTIO_ID_NET),
    PCI_DEVICE_ENTRY(VIRTIO_PCI_VENDOR, VIRTIO_PCI_TRANSITIONAL_BLOCK),
    PCI_DEVICE_ENTRY(VIRTIO_PCI_VENDOR, VIRTIO_PCI_MODERN_DEVICE_BASE + VIRTIO_ID_BLOCK),
    PCI_DEVICE_ENTRY(VIRTIO_PCI_VENDOR, VIRTIO_PCI_MODERN_DEVICE_BASE + VIRTIO_ID_GPU),
    PCI_DEVICE_ENTRY(VIRTIO_PCI_VENDOR, VIRTIO_PCI_MODERN_DEVICE_BASE + VIRTIO_ID_SOUND),
    PCI_TABLE_END,
};

static device_driver_t virtio_pci_driver = {
    .name = "virtio-pci", .bus = &pci_bus_type, .identifiers = virtio_pci_identifiers, .probe = virtio_pci_probe,
};

void virtio_bus_initialize(void) {
    if (!bus_register(&virtio_bus_type) || !driver_register(&virtio_pci_driver)) serial_puts("[virtio] bus registration failed\n");
}
