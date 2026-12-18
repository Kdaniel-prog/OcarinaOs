/* kernel/drivers/gpu/self_test/gpu_self_test.c — GPU test boot: the same checks run on a QEMU GPU, a passed-through card or bare metal (see docs/drivers/gpu-testing.md). */
#include "gpu_self_test.h"
#include "drivers/gpu/gpu_identification.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "drivers/gpu/virtio/virtio_gpu.h"
#include "hal/bus/virtio.h"
#include "hal/platform/serial.h"
#include "core/boot_parameters.h"
#include "mm/physical/dma.h"
#include "mm/virtual/vmm.h"
#include "sched/process.h"
#include "sched/sched.h"
#include <stddef.h>

#define GPU_TEST_LINE_CAPACITY      256
#define PCI_STANDARD_BAR_COUNT      6
#define PCI_OFFSET_COMMAND          0x04
#define PCI_ALL_ONES                0xFFFFFFFFu
#define PCI_CAPABILITY_POWER_MANAGEMENT 0x01
#define PCI_EXPRESS_DEVICE_CAPABILITIES 0x04
#define PCI_EXPRESS_FLR_CAPABLE     (1u << 28)
#define REGISTER_WINDOW_SIZE        4096
#define MSI_ADDRESS_MASK            0xFFF00000u
#define MSI_ADDRESS_BASE            0xFEE00000u
#define MSI_DATA_VECTOR_MASK        0xFF
#define MSI_ADDRESS_OFFSET          4
#define MSIX_ENTRY_ADDRESS_LOW      0
#define MSIX_ENTRY_DATA             2
#define NVIDIA_VENDOR               0x10DE
#define NVIDIA_PMC_BOOT_0           0          /* NV_PMC_BOOT_0 (envytools, open-gpu-doc): chipset in bits 20-28 */
#define NVIDIA_CHIPSET_SHIFT        20
#define NVIDIA_CHIPSET_MASK         0x1FF
#define RESIZABLE_BAR_CAPABILITY    0x04       /* PCIe 6.0 section 7.8.6: sizes 1 MiB << (bit - 4) in bits 4-31 */
#define RESIZABLE_BAR_CONTROL       0x08
#define RESIZABLE_BAR_INDEX_MASK    0x7
#define RESIZABLE_BAR_COUNT_SHIFT   5
#define RESIZABLE_BAR_COUNT_MASK    0x7
#define RESIZABLE_BAR_ENTRY_SIZE    8
#define RESIZABLE_BAR_FIRST_SIZE_BIT 4
#define RESIZABLE_BAR_CURRENT_SHIFT 8          /* control bits 8-13: current size, 1 MiB << value */
#define RESIZABLE_BAR_CURRENT_MASK  0x3F
#define MEBIBYTE                    (1ULL << 20)
#define PIXEL_BYTES                 4
#define PIXEL_TEST_FLIP             0x00FFFFFFu
#define FEATURE_SELECT_TEST_VALUE   1

typedef struct {
    gpu_test_subject_t          subject;
    const gpu_vendor_profile_t *profile;     /* NULL for a vendor without a profile */
    int                         primary;     /* scans out the firmware framebuffer */
    int                         in_use;      /* primary or driven: read-only checks, no reset */
    pci_bar_t                   bars[PCI_STANDARD_BAR_COUNT];
    uint8_t                     sized_bars;  /* bit per BAR in bars[] */
    uint64_t                    register_physical;
    volatile uint32_t          *registers;   /* one uncached page at register_physical */
} gpu_under_test_t;

static const char *const status_names[] = { "PASS", "FAIL", "SKIP" };

void gpu_test_report(const gpu_test_subject_t *subject, const char *check, gpu_test_status_t status, const char *detail) {
    char buffer[GPU_TEST_LINE_CAPACITY];
    text_t line = TEXT_INITIALIZER(buffer);
    text_append(&line, "GPU-TEST ");
    text_append(&line, status_names[status]);
    text_append_character(&line, ' ');
    text_append(&line, subject->profile);
    text_append_character(&line, ' ');
    text_append_hex(&line, subject->device->bus, 2, 0);
    text_append_character(&line, ':');
    text_append_hex(&line, subject->device->device, 2, 0);
    text_append_character(&line, '.');
    text_append_decimal(&line, subject->device->function);
    text_append_character(&line, ' ');
    text_append(&line, check);
    text_append(&line, ": ");
    text_append(&line, detail);
    text_append_character(&line, '\n');
    serial_puts(line.buffer);
}

void gpu_test_append_size(text_t *text, uint64_t bytes) {
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    uint32_t unit = 0;
    while (bytes >= 1024 && !(bytes & 1023) && unit + 1 < sizeof(units) / sizeof(units[0])) { bytes >>= 10; unit++; }
    text_append_decimal(text, bytes);
    text_append_character(text, ' ');
    text_append(text, units[unit]);
}

static int is_virtio(const gpu_under_test_t *gpu) { return gpu->subject.device->vendor_id == VIRTIO_PCI_VENDOR; }
static int is_physical(const gpu_under_test_t *gpu) { return gpu->profile && gpu->profile->physical; }

static void append_location(text_t *text, const char *label, uint64_t address) {
    text_append(text, label);
    text_append(text, "0x");
    text_append_hex_short(text, address, 0);
}

static void check_identify(gpu_under_test_t *gpu) {
    const pci_device_t *device = gpu->subject.device;
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    text_append_hex(&detail, device->vendor_id, 4, 0);
    text_append_character(&detail, ':');
    text_append_hex(&detail, device->device_id, 4, 0);
    text_append(&detail, " rev ");
    text_append_hex(&detail, device->revision, 2, 0);
    text_append(&detail, " class ");
    text_append_hex(&detail, (uint64_t)device->class_code << 8 | device->subclass, 4, 0);
    text_append(&detail, gpu->profile ? " " : " vendor without a test profile");
    if (gpu->profile) text_append(&detail, gpu->profile->vendor_name);
    text_append(&detail, gpu->primary ? ", primary display" : gpu->in_use ? ", driven" : ", idle");
    int present = pci_configuration_read16(device, 0) == device->vendor_id;
    gpu_test_report(&gpu->subject, "identify", !present ? GPU_TEST_FAIL : gpu->profile ? GPU_TEST_PASS : GPU_TEST_SKIP, detail.buffer);
}

static void check_device_id(gpu_under_test_t *gpu) {
    const char *name = gpu_known_device_name(gpu->subject.device->vendor_id, gpu->subject.device->device_id);
    gpu_test_report(&gpu->subject, "device-id", name ? GPU_TEST_PASS : GPU_TEST_SKIP, name ? name : "device ID not in the known-device table");
}

static void append_capability(text_t *text, const pci_device_t *device, uint8_t capability_id, const char *name) {
    if (!pci_find_capability(device, capability_id, 0)) return;
    text_append_character(text, ' ');
    text_append(text, name);
}

static void check_config_space(gpu_under_test_t *gpu) {
    const pci_device_t *device = gpu->subject.device;
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    text_append(&detail, "capabilities:");
    append_capability(&detail, device, PCI_CAPABILITY_POWER_MANAGEMENT, "PM");
    append_capability(&detail, device, PCI_CAPABILITY_MSI, "MSI");
    append_capability(&detail, device, PCI_CAPABILITY_MSIX, "MSI-X");
    append_capability(&detail, device, PCI_CAPABILITY_EXPRESS, "PCIe");
    if (pci_find_extended_capability(device, PCI_EXTENDED_CAPABILITY_RESIZABLE_BAR)) text_append(&detail, " ReBAR");
    int command_ok = 1;
    if (!gpu->in_use) {
        pci_enable(device, PCI_COMMAND_MEMORY_SPACE);
        command_ok = (pci_configuration_read16(device, PCI_OFFSET_COMMAND) & PCI_COMMAND_MEMORY_SPACE) != 0;
        text_append(&detail, command_ok ? "; command register write/readback" : "; command register did not take the write");
    }
    gpu_test_report(&gpu->subject, "config-space", command_ok ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

static void append_bar(text_t *detail, int bar_index, const pci_bar_t *bar) {
    text_append(detail, " BAR");
    text_append_decimal(detail, (uint64_t)bar_index);
    text_append_character(detail, ' ');
    gpu_test_append_size(detail, bar->size);
    text_append(detail, bar->is_io_space ? " I/O" : bar->is_64_bit ? " 64-bit" : " 32-bit");
    if (bar->is_prefetchable) text_append(detail, " prefetchable");
}

/* Size probes disturb a device that decodes, so a device in use only reports addresses. */
static void size_bars(gpu_under_test_t *gpu, text_t *detail) {
    for (int bar_index = 0; bar_index < PCI_STANDARD_BAR_COUNT; bar_index++) {
        pci_bar_t *bar = &gpu->bars[bar_index];
        if (!pci_read_bar(gpu->subject.device, bar_index, bar)) continue;
        gpu->sized_bars |= (uint8_t)(1u << bar_index);
        append_bar(detail, bar_index, bar);
        if (bar->is_64_bit) bar_index++;
    }
}

static uint64_t register_window(const gpu_under_test_t *gpu) {
    if (is_virtio(gpu)) return virtio_pci_common_configuration_address(gpu->subject.device);
    if (!gpu->profile || gpu->profile->register_bar == GPU_NO_BAR) return 0;
    return pci_bar_address(gpu->subject.device, gpu->profile->register_bar);
}

static void check_bars(gpu_under_test_t *gpu) {
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    text_append(&detail, gpu->in_use ? "in use, not size-probed" : "sized:");
    if (!gpu->in_use) size_bars(gpu, &detail);
    gpu->register_physical = register_window(gpu);
    if (gpu->register_physical) append_location(&detail, gpu->in_use ? ", registers at " : "; registers at ", gpu->register_physical);
    int expected = gpu->profile && (gpu->profile->register_bar != GPU_NO_BAR || is_virtio(gpu));
    gpu_test_report(&gpu->subject, "bars", gpu->register_physical || !expected ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

static void mmio_register_test(gpu_under_test_t *gpu, text_t *detail, int *passed) {
    volatile uint32_t *registers = gpu->registers;
    uint32_t first = registers[NVIDIA_PMC_BOOT_0];
    *passed = first != PCI_ALL_ONES;
    if (gpu->subject.device->vendor_id == NVIDIA_VENDOR) {
        append_location(detail, "PMC_BOOT_0 ", first);
        append_location(detail, ", chipset ", (first >> NVIDIA_CHIPSET_SHIFT) & NVIDIA_CHIPSET_MASK);
    } else if (is_virtio(gpu) && !gpu->in_use) {
        registers[VIRTIO_COMMON_DEVICE_FEATURE_SELECT / 4] = FEATURE_SELECT_TEST_VALUE;
        *passed = *passed && registers[VIRTIO_COMMON_DEVICE_FEATURE_SELECT / 4] == FEATURE_SELECT_TEST_VALUE;
        registers[VIRTIO_COMMON_DEVICE_FEATURE_SELECT / 4] = 0;
        text_append(detail, "common configuration feature select written and read back");
    } else {
        append_location(detail, "first register reads ", first);
    }
    if (first == PCI_ALL_ONES) text_append(detail, " (all ones: the device does not decode)");
}

static void check_mmio(gpu_under_test_t *gpu) {
    if (!gpu->register_physical) {
        gpu_test_report(&gpu->subject, "mmio", GPU_TEST_SKIP, "no register BAR known for this device");
        return;
    }
    gpu->registers = (volatile uint32_t *)vmm_map_mmio(gpu->register_physical, REGISTER_WINDOW_SIZE);
    if (!gpu->registers) { gpu_test_report(&gpu->subject, "mmio", GPU_TEST_FAIL, "ioremap of the register window failed"); return; }
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    int passed;
    mmio_register_test(gpu, &detail, &passed);
    gpu_test_report(&gpu->subject, "mmio", passed ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

static void interrupt_ignored(void *context) { (void)context; }

/* The message the kernel wrote must target the local APIC with a dynamic vector. */
static int message_programmed(uint32_t address, uint32_t data) {
    return (address & MSI_ADDRESS_MASK) == MSI_ADDRESS_BASE && (data & MSI_DATA_VECTOR_MASK) >= IDT_VECTOR_DYNAMIC_FIRST;
}

static int interrupt_routing_verified(const pci_device_t *device, pci_interrupt_mode_t mode) {
    if (mode == PCI_INTERRUPT_MSIX) {
        volatile uint32_t *table = pci_msix_table_mapped(device);
        return table && message_programmed(table[MSIX_ENTRY_ADDRESS_LOW], table[MSIX_ENTRY_DATA]);
    }
    uint8_t msi = pci_find_capability(device, PCI_CAPABILITY_MSI, 0);
    return mode == PCI_INTERRUPT_MSI && msi && (pci_configuration_read32(device, (uint16_t)(msi + MSI_ADDRESS_OFFSET)) & MSI_ADDRESS_MASK) == MSI_ADDRESS_BASE;
}

static void check_interrupts(gpu_under_test_t *gpu) {
    const pci_device_t *device = gpu->subject.device;
    uint16_t table_size = pci_msix_table_size(device);
    int has_msi = pci_find_capability(device, PCI_CAPABILITY_MSI, 0) != 0;
    if (!table_size && !has_msi) { gpu_test_report(&gpu->subject, "interrupts", GPU_TEST_SKIP, "no MSI or MSI-X capability"); return; }
    if (gpu->in_use) { gpu_test_report(&gpu->subject, "interrupts", GPU_TEST_PASS, "message interrupts available; not attached while the card is in use"); return; }
    pci_interrupt_mode_t mode = pci_attach_interrupt(device, interrupt_ignored, gpu);
    int verified = (mode == PCI_INTERRUPT_MSIX || mode == PCI_INTERRUPT_MSI) && interrupt_routing_verified(device, mode);
    if (mode != PCI_INTERRUPT_NONE) pci_detach_interrupt(device, interrupt_ignored, gpu);
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    text_append(&detail, mode == PCI_INTERRUPT_MSIX ? "MSI-X entry 0" : "MSI message");
    text_append(&detail, verified ? " programmed for a local APIC vector, read back and released" : " not programmed as expected");
    if (is_physical(gpu)) text_append(&detail, "; raising one needs the native driver");
    gpu_test_report(&gpu->subject, "interrupts", verified ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

/* Writes one framebuffer pixel through a fresh write-combining mapping, reads it back and restores it. */
static int framebuffer_pixel_round_trip(uint64_t pixel_physical) {
    volatile uint32_t *pixel = (volatile uint32_t *)vmm_map_mmio_write_combining(pixel_physical, PIXEL_BYTES);
    if (!pixel) return 0;
    uint32_t original = *pixel;
    *pixel = original ^ PIXEL_TEST_FLIP;
    dma_memory_barrier();
    int passed = *pixel == (original ^ PIXEL_TEST_FLIP);
    *pixel = original;
    dma_memory_barrier();
    vmm_unmap_mmio(pixel);
    return passed;
}

typedef struct {
    uint64_t current;   /* the size the BAR decodes now, read without a size probe */
    uint64_t maximum;
} resizable_bar_t;

/* The Resizable BAR entry of bar_index; 0 when the device has none. */
static int resizable_bar_read(const pci_device_t *device, int bar_index, resizable_bar_t *sizes) {
    uint16_t capability = pci_find_extended_capability(device, PCI_EXTENDED_CAPABILITY_RESIZABLE_BAR);
    if (!capability) return 0;
    uint32_t count = (pci_configuration_read32(device, (uint16_t)(capability + RESIZABLE_BAR_CONTROL)) >> RESIZABLE_BAR_COUNT_SHIFT) & RESIZABLE_BAR_COUNT_MASK;
    for (uint32_t entry = 0; entry < count; entry++) {
        uint16_t offset = (uint16_t)(capability + entry * RESIZABLE_BAR_ENTRY_SIZE);
        uint32_t control = pci_configuration_read32(device, (uint16_t)(offset + RESIZABLE_BAR_CONTROL));
        if ((int)(control & RESIZABLE_BAR_INDEX_MASK) != bar_index) continue;
        uint32_t supported = pci_configuration_read32(device, (uint16_t)(offset + RESIZABLE_BAR_CAPABILITY)) >> RESIZABLE_BAR_FIRST_SIZE_BIT;
        sizes->current = MEBIBYTE << ((control >> RESIZABLE_BAR_CURRENT_SHIFT) & RESIZABLE_BAR_CURRENT_MASK);
        sizes->maximum = supported ? MEBIBYTE << (31 - __builtin_clz(supported)) : 0;
        return 1;
    }
    return 0;
}

static void append_resizable_bar(text_t *detail, const gpu_under_test_t *gpu, int with_current) {
    resizable_bar_t sizes;
    int aperture = gpu->profile ? gpu->profile->aperture_bar : GPU_NO_BAR;
    if (aperture == GPU_NO_BAR || !resizable_bar_read(gpu->subject.device, aperture, &sizes)) return;
    if (with_current) { text_append(detail, "; Resizable BAR: aperture "); gpu_test_append_size(detail, sizes.current); }
    text_append(detail, with_current ? " of up to " : ", resizable up to ");
    gpu_test_append_size(detail, sizes.maximum);
}

static void check_primary_vram(gpu_under_test_t *gpu) {
    uint64_t framebuffer = virt_to_phys(fb_get_base());
    uint64_t last_pixel = (fb_get_height() - 1) * fb_get_pitch() + (fb_get_width() - 1) * PIXEL_BYTES;
    int passed = framebuffer_pixel_round_trip(framebuffer + last_pixel);
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    append_location(&detail, "firmware framebuffer at ", framebuffer);
    text_append(&detail, passed ? ": pixel written and read back through the aperture" : ": pixel write did not read back");
    append_resizable_bar(&detail, gpu, 1);
    gpu_test_report(&gpu->subject, "vram", passed ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

static void check_vram(gpu_under_test_t *gpu) {
    if (gpu->primary) { check_primary_vram(gpu); return; }
    if (gpu->in_use) { gpu_test_report(&gpu->subject, "vram", GPU_TEST_SKIP, "driven by a native driver, not probed"); return; }
    int aperture = gpu->profile ? gpu->profile->aperture_bar : GPU_NO_BAR;
    if (aperture == GPU_NO_BAR) { gpu_test_report(&gpu->subject, "vram", GPU_TEST_SKIP, "no VRAM aperture: resources live in system RAM"); return; }
    if (!(gpu->sized_bars & (1u << aperture)) || gpu->bars[aperture].is_io_space) {
        gpu_test_report(&gpu->subject, "vram", GPU_TEST_FAIL, "the profile's aperture BAR is missing");
        return;
    }
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    text_append(&detail, "aperture ");
    gpu_test_append_size(&detail, gpu->bars[aperture].size);
    append_resizable_bar(&detail, gpu, 0);
    if (is_physical(gpu)) text_append(&detail, "; the VRAM size itself needs the native driver");
    gpu_test_report(&gpu->subject, "vram", GPU_TEST_PASS, detail.buffer);
}

static void check_command_submission(gpu_under_test_t *gpu) {
    if (gpu_driver_bound(gpu->subject.device)) {
        int active = virtio_gpu_active();
        gpu_test_report(&gpu->subject, "command-submission", active ? GPU_TEST_PASS : GPU_TEST_FAIL,
                        active ? "virtio_gpu control queue completes commands" : "virtio_gpu is not active");
    } else if (is_physical(gpu)) {
        gpu_test_report(&gpu->subject, "command-submission", GPU_TEST_SKIP, "needs the native driver (backlog GPU-2 to GPU-4)");
    } else {
        gpu_test_report(&gpu->subject, "command-submission", GPU_TEST_SKIP, "no driver bound to this device");
    }
}

static int flr_capable(const pci_device_t *device) {
    uint8_t express = pci_find_capability(device, PCI_CAPABILITY_EXPRESS, 0);
    return express && (pci_configuration_read32(device, (uint16_t)(express + PCI_EXPRESS_DEVICE_CAPABILITIES)) & PCI_EXPRESS_FLR_CAPABLE);
}

static int bars_unchanged(const gpu_under_test_t *gpu) {
    for (int bar_index = 0; bar_index < PCI_STANDARD_BAR_COUNT; bar_index++)
        if ((gpu->sized_bars & (1u << bar_index)) && !gpu->bars[bar_index].is_io_space &&
            pci_bar_address(gpu->subject.device, bar_index) != gpu->bars[bar_index].address) return 0;
    return 1;
}

/* A virtio function forgets its device status on reset, which proves the FLR reached the device. */
static void check_function_reset(gpu_under_test_t *gpu) {
    volatile uint8_t *status = gpu->registers && is_virtio(gpu) ? (volatile uint8_t *)gpu->registers + VIRTIO_COMMON_DEVICE_STATUS : NULL;
    if (status) *status = VIRTIO_STATUS_ACKNOWLEDGE;
    if (!pci_function_reset(gpu->subject.device)) { gpu_test_report(&gpu->subject, "reset", GPU_TEST_FAIL, "FLR started but the function did not come back"); return; }
    int restored = bars_unchanged(gpu) && (pci_configuration_read16(gpu->subject.device, PCI_OFFSET_COMMAND) & PCI_COMMAND_MEMORY_SPACE);
    int cleared = !status || *status == 0;
    gpu_test_report(&gpu->subject, "reset", restored && cleared ? GPU_TEST_PASS : GPU_TEST_FAIL,
                    !restored ? "configuration space not restored after FLR"
                    : !cleared ? "device state survived the FLR"
                    : status ? "function level reset cleared the device status, BARs and command restored"
                             : "function level reset done, BARs and command restored");
}

static void check_reset(gpu_under_test_t *gpu) {
    int capable = flr_capable(gpu->subject.device);
    if (gpu->in_use) gpu_test_report(&gpu->subject, "reset", GPU_TEST_SKIP, "in use");
    else if (is_physical(gpu))
        gpu_test_report(&gpu->subject, "reset", GPU_TEST_SKIP, capable ? "FLR capable; not attempted without a native driver to re-initialize the GPU"
                                                                       : "no FLR; vendor reset (BACO, mode1, PSP) needs the native driver");
    else if (!capable) gpu_test_report(&gpu->subject, "reset", GPU_TEST_SKIP, "no function level reset capability");
    else check_function_reset(gpu);
}

/* With decoding off the device must stop answering (real hardware master-aborts to all ones) and answer again once it is back on. */
static void check_error_handling(gpu_under_test_t *gpu) {
    if (gpu->in_use || is_physical(gpu) || !gpu->registers || !is_virtio(gpu)) {
        gpu_test_report(&gpu->subject, "error-handling", GPU_TEST_SKIP,
                        gpu->in_use ? "in use" : is_physical(gpu) ? "device error recovery needs the native driver" : "no writable test register");
        return;
    }
    const pci_device_t *device = gpu->subject.device;
    volatile uint32_t *feature_select = gpu->registers + VIRTIO_COMMON_DEVICE_FEATURE_SELECT / 4;
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND);
    *feature_select = FEATURE_SELECT_TEST_VALUE;
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, (uint16_t)(command & ~PCI_COMMAND_MEMORY_SPACE));
    uint32_t while_off = *feature_select;
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, command);
    int passed = while_off != FEATURE_SELECT_TEST_VALUE && *feature_select == FEATURE_SELECT_TEST_VALUE;
    *feature_select = 0;
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    append_location(&detail, "decoding off: the register read ", while_off);
    text_append(&detail, passed ? " instead of the device's value, which came back with decoding on" : ", the device still answered or never came back");
    gpu_test_report(&gpu->subject, "error-handling", passed ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

static void gpu_test_device(const pci_device_t *device, const pci_device_t *primary) {
    gpu_under_test_t gpu = { .subject = { NULL, device }, .profile = gpu_vendor_profile(device->vendor_id), .primary = device == primary };
    gpu.subject.profile = gpu.profile ? gpu.profile->profile : "other";
    gpu.in_use = gpu.primary || gpu_driver_bound(device);
    check_identify(&gpu);
    check_device_id(&gpu);
    check_config_space(&gpu);
    check_bars(&gpu);
    check_mmio(&gpu);
    check_interrupts(&gpu);
    check_vram(&gpu);
    check_command_submission(&gpu);
    check_reset(&gpu);
    check_error_handling(&gpu);
    if (gpu.registers) vmm_unmap_mmio(gpu.registers);
}

static void self_test_thread_main(void) {
    const pci_device_t *primary = gpu_primary_device();
    uint64_t adapters = 0;
    for (int index = 0; index < pci_device_count(); index++) {
        const pci_device_t *device = pci_device_at(index);
        if (device->class_code != PCI_CLASS_DISPLAY) continue;
        gpu_test_device(device, primary);
        adapters++;
    }
    gpu_synthetic_test_run();
    serial_puts("GPU-TEST DONE ");
    serial_put_decimal(adapters);
    serial_puts(" display adapters\n");
    thread_exit();
}

void gpu_self_test_start(void) {
    if (!boot_parameters_self_test("gpu")) return;
    process_t *process = process_create(PERSONALITY_KERNEL);
    thread_t *thread = process ? thread_create(process, self_test_thread_main) : NULL;
    if (thread) sched_add_thread(thread);
    else serial_puts("[GPU] self-test thread could not be created\n");
}
