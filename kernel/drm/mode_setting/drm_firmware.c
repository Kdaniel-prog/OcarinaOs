/* Fixed-mode DRM scanout for firmware XRGB8888 displays. All state changes run under mode_lock. */
#include "drm/drm_private.h"
#include "hal/bus/pci.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"

#define FIRMWARE_RESOURCE UINT32_MAX

static drm_rectangle_t viewport;
static uint32_t active_resource;
static page_runs_t saved_console;

static const char *display_vendor(uint16_t vendor) {
    switch (vendor) {
    case 0x1002: return "AMD";
    case 0x10de: return "NVIDIA";
    case 0x8086: return "Intel";
    default: return "PCI";
    }
}

/* Hybrid laptops can have several display functions. The firmware surface does not identify their owner. */
static int firmware_probe(void) {
    for (int index = 0; index < pci_device_count(); index++) {
        const pci_device_t *device = pci_device_at(index);
        if (!device || device->class_code != 0x03) continue;
        serial_puts("[DRM] display ");
        serial_puts(display_vendor(device->vendor_id));
        serial_puts(" ");
        serial_put_hex(device->vendor_id, 4);
        serial_puts(":");
        serial_put_hex(device->device_id, 4);
        serial_puts(" ");
        if (device->driver_model_device) serial_puts(device->driver_model_device->name);
        serial_puts(" (no native driver)\n");
    }
    return fb_get_base() && fb_get_width() >= DRM_DIMENSION_MIN && fb_get_height() >= DRM_DIMENSION_MIN &&
           fb_get_width() <= DRM_DIMENSION_MAX && fb_get_height() <= DRM_DIMENSION_MAX &&
           fb_get_pitch() >= fb_get_width() * DRM_BYTES_PER_PIXEL && fb_get_pitch() <= UINT32_MAX / fb_get_height();
}

static void firmware_display(drm_display_t *display) {
    *display = (drm_display_t){ .width = fb_get_width(), .height = fb_get_height() };
}

static void console_copy(int restore) {
    uint64_t remaining = fb_get_height() * fb_get_pitch();
    uint8_t *pixels = fb_get_base();
    for (uint32_t index = 0; index < saved_console.run_count; index++) {
        const page_run_t *run = page_runs_entry(&saved_console, index);
        void *storage = phys_to_virt(run->physical_address);
        uint64_t bytes = run->page_count * DRM_PAGE_SIZE;
        if (bytes > remaining) bytes = remaining;
        if (restore) drm_copy(pixels, storage, bytes);
        else drm_copy(storage, pixels, bytes);
        pixels += bytes;
        remaining -= bytes;
    }
}

static int firmware_scanout(uint32_t resource, const drm_rectangle_t *visible) {
    if (resource && (visible->width != fb_get_width() || visible->height != fb_get_height())) return 0;
    if (!resource || resource == FIRMWARE_RESOURCE) {
        if (saved_console.run_count) {
            console_copy(1);
            page_runs_free(&saved_console);
            saved_console = (page_runs_t){0};
        }
    } else if (!saved_console.run_count) {
        uint64_t bytes = fb_get_height() * fb_get_pitch();
        if (!page_runs_allocate(&saved_console, (bytes + DRM_PAGE_SIZE - 1) / DRM_PAGE_SIZE, MEMORY_TAG)) return 0;
        console_copy(0);
    }
    __asm__ volatile("sfence" ::: "memory");
    active_resource = resource;
    viewport = *visible;
    return 1;
}

static int copy_row(const gem_object_t *object, uint64_t offset, uint8_t *destination, uint64_t bytes) {
    if (offset > object->size || bytes > object->size - offset) return 0;
    while (bytes) {
        const page_run_t *run = page_runs_find(&object->guest_memory, offset / DRM_PAGE_SIZE);
        if (!run) return 0;
        uint64_t position = offset - run->first_page * DRM_PAGE_SIZE;
        uint64_t length = run->page_count * DRM_PAGE_SIZE - position;
        if (length > bytes) length = bytes;
        drm_copy(destination, phys_to_virt(run->physical_address + position), length);
        offset += length;
        destination += length;
        bytes -= length;
    }
    return 1;
}

static int firmware_flush(const drm_framebuffer_t *framebuffer, const drm_rectangle_t *damage) {
    if (!framebuffer->object || framebuffer->resource_id != active_resource) return 1;
    uint32_t left = damage->x > viewport.x ? damage->x : viewport.x;
    uint32_t top = damage->y > viewport.y ? damage->y : viewport.y;
    uint32_t right = damage->x + damage->width, bottom = damage->y + damage->height;
    if (right > viewport.x + viewport.width) right = viewport.x + viewport.width;
    if (bottom > viewport.y + viewport.height) bottom = viewport.y + viewport.height;
    if (left >= right || top >= bottom) return 1;
    for (uint32_t y = top; y < bottom; y++) {
        uint64_t offset = (uint64_t)y * framebuffer->pitch + left * DRM_BYTES_PER_PIXEL;
        uint8_t *row = fb_get_base() + (y - viewport.y) * fb_get_pitch() + (left - viewport.x) * DRM_BYTES_PER_PIXEL;
        if (!copy_row(framebuffer->object, offset, row, (right - left) * DRM_BYTES_PER_PIXEL)) return 0;
    }
    __asm__ volatile("sfence" ::: "memory");
    return 1;
}

const drm_driver_t firmware_driver = {
    .name = "simpledrm", .date = "0", .description = "Firmware framebuffer",
    .version_major = 1, .display_only = 1, .firmware_resource_id = FIRMWARE_RESOURCE,
    .probe = firmware_probe, .display = firmware_display,
    .scanout_set = firmware_scanout, .framebuffer_flush = firmware_flush,
};
