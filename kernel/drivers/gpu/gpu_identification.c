/* kernel/drivers/gpu/gpu_identification.c — which display adapters are present and who drives them (see docs/drivers/gpu-testing.md). */
#include "gpu_identification.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "drivers/gpu/virtio/virtio_gpu.h"
#include "hal/platform/serial.h"
#include "lib/text/text.h"
#include "mm/virtual/vmm.h"
#include <stddef.h>

#define GPU_LOG_LINE_CAPACITY    192
#define PCI_STANDARD_BAR_COUNT   6
#define PCI_OFFSET_BAR0          0x10
#define PCI_BAR_IO_SPACE         0x1
#define PCI_BAR_TYPE_64_BIT      0x4
#define GPU_IDENTIFIER(vendor, device) ((uint32_t)(vendor) << 16 | (uint32_t)(device))

static const gpu_vendor_profile_t vendor_profiles[] = {
    { 0x1002, "amd",      "AMD",    5,          0,          1 },   /* rmmio is BAR 5 since Bonaire (amdgpu_device_init) */
    { 0x10DE, "nvidia",   "NVIDIA", 0,          1,          1 },
    { 0x8086, "intel",    "Intel",  0,          2,          1 },
    { 0x1AF4, "virtio",   "VirtIO", GPU_NO_BAR, GPU_NO_BAR, 0 },
    { 0x1234, "qemu-vga", "QEMU",   2,          0,          0 },
};
#define GPU_VENDOR_PROFILE_COUNT (sizeof(vendor_profiles) / sizeof(vendor_profiles[0]))

typedef struct {
    uint32_t    identifier;   /* vendor << 16 | device */
    const char *name;
} gpu_known_device_t;

/* Sorted by identifier for the binary search; the owner's lab and main-PC cards are 743F and 7550. */
static const gpu_known_device_t known_devices[] = {
    { GPU_IDENTIFIER(0x1002, 0x73BF), "Radeon RX 6800 / 6900 series (Navi 21, RDNA2)" },
    { GPU_IDENTIFIER(0x1002, 0x73DF), "Radeon RX 6700 series (Navi 22, RDNA2)" },
    { GPU_IDENTIFIER(0x1002, 0x73FF), "Radeon RX 6600 series (Navi 23, RDNA2)" },
    { GPU_IDENTIFIER(0x1002, 0x743F), "Radeon RX 6400 / 6500 XT (Navi 24, RDNA2)" },
    { GPU_IDENTIFIER(0x1002, 0x744C), "Radeon RX 7900 series (Navi 31, RDNA3)" },
    { GPU_IDENTIFIER(0x1002, 0x747E), "Radeon RX 7700 / 7800 XT (Navi 32, RDNA3)" },
    { GPU_IDENTIFIER(0x1002, 0x7480), "Radeon RX 7600 series (Navi 33, RDNA3)" },
    { GPU_IDENTIFIER(0x1002, 0x7550), "Radeon RX 9070 / 9070 XT (Navi 48, RDNA4)" },
    { GPU_IDENTIFIER(0x10DE, 0x2684), "GeForce RTX 4090 (AD102, Ada)" },
    { GPU_IDENTIFIER(0x10DE, 0x2704), "GeForce RTX 4080 (AD103, Ada)" },
    { GPU_IDENTIFIER(0x1234, 0x1111), "standard VGA / Bochs display" },
    { GPU_IDENTIFIER(0x1AF4, 0x1050), "VirtIO GPU" },
    { GPU_IDENTIFIER(0x8086, 0x56A0), "Arc A770 (DG2, Alchemist)" },
    { GPU_IDENTIFIER(0x8086, 0x56A1), "Arc A750 (DG2, Alchemist)" },
    { GPU_IDENTIFIER(0x8086, 0xE20B), "Arc B580 (BMG, Battlemage)" },
};
#define GPU_KNOWN_DEVICE_COUNT (sizeof(known_devices) / sizeof(known_devices[0]))

const gpu_vendor_profile_t *gpu_vendor_profile(uint16_t vendor_id) {
    for (uint32_t index = 0; index < GPU_VENDOR_PROFILE_COUNT; index++)
        if (vendor_profiles[index].vendor_id == vendor_id) return &vendor_profiles[index];
    return NULL;
}

const char *gpu_known_device_name(uint16_t vendor_id, uint16_t device_id) {
    uint32_t wanted = GPU_IDENTIFIER(vendor_id, device_id);
    uint32_t low = 0, high = GPU_KNOWN_DEVICE_COUNT;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (known_devices[middle].identifier == wanted) return known_devices[middle].name;
        if (known_devices[middle].identifier < wanted) low = middle + 1;
        else high = middle;
    }
    return NULL;
}

/* Highest memory BAR address of device at or below physical, 0 when none. */
static uint64_t closest_bar_below(const pci_device_t *device, uint64_t physical) {
    uint64_t closest = 0;
    for (int bar_index = 0; bar_index < PCI_STANDARD_BAR_COUNT; bar_index++) {
        uint32_t low = pci_configuration_read32(device, (uint16_t)(PCI_OFFSET_BAR0 + bar_index * 4));
        if (low & PCI_BAR_IO_SPACE) continue;
        uint64_t address = pci_bar_address(device, bar_index);
        if (low & PCI_BAR_TYPE_64_BIT) bar_index++;
        if (address && address <= physical && address > closest) closest = address;
    }
    return closest;
}

/* BARs never overlap, so the framebuffer belongs to the adapter with the closest BAR below it. */
const pci_device_t *gpu_primary_device(void) {
    if (!fb_get_base()) return NULL;
    uint64_t framebuffer = virt_to_phys(fb_get_base());
    const pci_device_t *primary = NULL;
    uint64_t best = 0;
    for (int index = 0; index < pci_device_count(); index++) {
        const pci_device_t *device = pci_device_at(index);
        if (device->class_code != PCI_CLASS_DISPLAY) continue;
        uint64_t address = closest_bar_below(device, framebuffer);
        if (address > best) { best = address; primary = device; }
    }
    return primary;
}

int gpu_driver_bound(const pci_device_t *device) {
    device_t *virtio = virtio_gpu_device();
    return virtio && virtio->parent == device->driver_model_device;
}

static void append_driver(text_t *line, const pci_device_t *device, const gpu_vendor_profile_t *profile) {
    if (gpu_driver_bound(device)) text_append(line, ", driver virtio_gpu");
    else if (profile && profile->physical) text_append(line, ", no native driver yet (firmware framebuffer only)");
    else text_append(line, ", no driver bound");
}

static void log_adapter(const pci_device_t *device, const pci_device_t *primary) {
    char buffer[GPU_LOG_LINE_CAPACITY];
    text_t line = TEXT_INITIALIZER(buffer);
    const gpu_vendor_profile_t *profile = gpu_vendor_profile(device->vendor_id);
    const char *name = gpu_known_device_name(device->vendor_id, device->device_id);
    text_append(&line, "[GPU] ");
    text_append_hex(&line, device->bus, 2, 0);
    text_append_character(&line, ':');
    text_append_hex(&line, device->device, 2, 0);
    text_append_character(&line, '.');
    text_append_decimal(&line, device->function);
    text_append_character(&line, ' ');
    text_append_hex(&line, device->vendor_id, 4, 0);
    text_append_character(&line, ':');
    text_append_hex(&line, device->device_id, 4, 0);
    text_append(&line, profile ? " " : " unknown vendor");
    if (profile) text_append(&line, profile->vendor_name);
    text_append(&line, " ");
    text_append(&line, name ? name : "(device ID not in the table)");
    if (profile) text_append(&line, profile->physical ? ", physical" : ", virtual");
    if (device == primary) text_append(&line, ", primary display");
    append_driver(&line, device, profile);
    text_append_character(&line, '\n');
    serial_puts(line.buffer);
}

void gpu_identification_log_all(void) {
    const pci_device_t *primary = gpu_primary_device();
    for (int index = 0; index < pci_device_count(); index++) {
        const pci_device_t *device = pci_device_at(index);
        if (device->class_code == PCI_CLASS_DISPLAY) log_adapter(device, primary);
    }
}
