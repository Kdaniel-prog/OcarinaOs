/* kernel/drivers/gpu/gpu_identification.h — display adapters: vendor profiles, known device IDs, boot log (see docs/drivers/gpu-testing.md). */
#pragma once
#include <stdint.h>
#include "hal/bus/pci.h"

#define GPU_NO_BAR        (-1)
#define PCI_CLASS_DISPLAY 0x03

/* Register and VRAM BARs follow each vendor's Linux driver (amdgpu rmmio, nouveau/nvkm, i915 GTTMMADR/GMADR). */
typedef struct {
    uint16_t    vendor_id;
    const char *profile;        /* test profile: amd, nvidia, intel, virtio, qemu-vga */
    const char *vendor_name;
    int8_t      register_bar;   /* GPU_NO_BAR: found through a capability (virtio) */
    int8_t      aperture_bar;   /* CPU-visible VRAM window, GPU_NO_BAR when resources live in system RAM */
    uint8_t     physical;       /* real silicon: only real hardware can test it, never QEMU */
} gpu_vendor_profile_t;

/* NULL for a vendor without a profile. */
const gpu_vendor_profile_t *gpu_vendor_profile(uint16_t vendor_id);
/* Marketing name of a known device, NULL when the ID is not in the table. */
const char *gpu_known_device_name(uint16_t vendor_id, uint16_t device_id);
/* The display adapter whose BAR holds the firmware framebuffer, NULL when none does. */
const pci_device_t *gpu_primary_device(void);
/* A native driver runs the adapter (virtio_gpu today): tests must not reset it or touch its registers. */
int gpu_driver_bound(const pci_device_t *device);
/* One [GPU] line per display adapter: identity, and whether a native driver runs it. */
void gpu_identification_log_all(void);
