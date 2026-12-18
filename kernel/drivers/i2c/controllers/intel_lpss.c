/* kernel/drivers/i2c/controllers/intel_lpss.c — Intel LPSS I2C controllers (PCI from Skylake on, ACPI on Haswell/Broadwell) driving the DesignWare core (see docs/drivers/i2c.md). */
#include "designware.h"
#include "hal/bus/pci.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "lib/memory.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/acpi/acpi_bus.h"
#include "hal/platform/serial.h"
#include <uacpi/acpi.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

/* LPSS private registers (Linux drivers/mfd/intel-lpss.c and drivers/acpi/x86/lpss.c). */
#define LPSS_PCI_PRIVATE_OFFSET      0x200
#define LPSS_PCI_PRIVATE_COUNT       64
#define LPSS_ACPI_PRIVATE_OFFSET     0x800
#define LPSS_ACPI_PRIVATE_COUNT      9
#define LPSS_CLOCK                   0x00
#define LPSS_CLOCK_ENABLE            0x01
#define LPSS_RESETS                  0x04
#define LPSS_RESETS_RELEASE_PCI      0x07       /* function, APB and integrated DMA out of reset */
#define LPSS_RESETS_RELEASE_ACPI     0x03       /* function and APB */
#define LPSS_REMAP_ADDRESS_LOW       0x40
#define LPSS_REMAP_ADDRESS_HIGH      0x44
#define LPSS_PRIVATE_LIMIT           64
#define REGISTER_BYTES               4
#define ACPI_LPSS_CLOCK_KILOHERTZ    100000     /* Linux clk-lpt "lpss_clk" */
#define FIRMWARE_TIMING_FIELDS       3          /* SSCN, FMCN: HCNT, LCNT, SDA hold */
#define ADDRESS_HEX_DIGITS           8
#define PCI_ID_HEX_DIGITS            4
#define VERSION_HEX_DIGITS           8
#define HERTZ_PER_KILOHERTZ          1000

typedef struct {
    uint32_t private_offset;
    uint32_t private_count;
    uint32_t reset_release;
} lpss_variant_t;

typedef struct {
    designware_controller_t controller;      /* first member: the controller is the LPSS device */
    const lpss_variant_t   *variant;
    volatile uint8_t       *private_registers;
    uint32_t                private_context[LPSS_PRIVATE_LIMIT];
    uint64_t                physical;
    const pci_device_t     *pci;             /* PCI glue */
    io_apic_line_t          line;            /* ACPI glue */
    int                     vector;
} lpss_t;

static const lpss_variant_t pci_variant = { LPSS_PCI_PRIVATE_OFFSET, LPSS_PCI_PRIVATE_COUNT, LPSS_RESETS_RELEASE_PCI };
static const lpss_variant_t acpi_variant = { LPSS_ACPI_PRIVATE_OFFSET, LPSS_ACPI_PRIVATE_COUNT, LPSS_RESETS_RELEASE_ACPI };

uint32_t designware_register_read(const designware_controller_t *controller, uint32_t offset) {
    return *(volatile uint32_t *)(controller->registers + offset);
}

void designware_register_write(const designware_controller_t *controller, uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(controller->registers + offset) = value;
}

static uint32_t private_read(const lpss_t *lpss, uint32_t offset) { return *(volatile uint32_t *)(lpss->private_registers + offset); }
static void private_write(const lpss_t *lpss, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(lpss->private_registers + offset) = value; }

static void context_save(lpss_t *lpss) {
    for (uint32_t index = 0; index < lpss->variant->private_count; index++) lpss->private_context[index] = private_read(lpss, index * REGISTER_BYTES);
}

/* Reset clears the DesignWare registers; the private context (clock gate, remap address, LTR) is written back after. */
static void lpss_reset(designware_controller_t *controller) {
    lpss_t *lpss = (lpss_t *)controller;
    private_write(lpss, LPSS_RESETS, 0);
    private_write(lpss, LPSS_RESETS, lpss->variant->reset_release);
    for (uint32_t index = 0; index < lpss->variant->private_count; index++)
        if (index * REGISTER_BYTES != LPSS_RESETS) private_write(lpss, index * REGISTER_BYTES, lpss->private_context[index]);
}

/* Linux intel_lpss_init_dev: out of reset, then the integrated DMA learns the BAR address. */
static void lpss_pci_start(lpss_t *lpss) {
    private_write(lpss, LPSS_RESETS, 0);
    private_write(lpss, LPSS_RESETS, LPSS_RESETS_RELEASE_PCI);
    private_write(lpss, LPSS_REMAP_ADDRESS_LOW, (uint32_t)lpss->physical);
    private_write(lpss, LPSS_REMAP_ADDRESS_HIGH, (uint32_t)(lpss->physical >> 32));
}

/* Haswell and Broadwell LPSS gate the controller clock in the first private register (Linux LPSS_CLK_GATE). */
static void lpss_acpi_start(lpss_t *lpss) {
    private_write(lpss, LPSS_CLOCK, private_read(lpss, LPSS_CLOCK) | LPSS_CLOCK_ENABLE);
}

/* SSCN and FMCN: Package { HCNT, LCNT, SDA hold } the firmware tuned for the board (Linux dw_i2c_acpi_params). */
static void firmware_timing(void *node, const char *method, designware_timing_t *timing) {
    uacpi_object *object = NULL;
    if (!node || uacpi_eval_simple_package(node, method, &object) != UACPI_STATUS_OK) return;
    uacpi_object_array array;
    uint64_t values[FIRMWARE_TIMING_FIELDS] = { 0, 0, 0 };
    int valid = uacpi_object_get_package(object, &array) == UACPI_STATUS_OK && array.count == FIRMWARE_TIMING_FIELDS;
    for (uint32_t index = 0; valid && index < FIRMWARE_TIMING_FIELDS; index++)
        valid = uacpi_object_get_integer(array.objects[index], &values[index]) == UACPI_STATUS_OK;
    if (valid) *timing = (designware_timing_t){ (uint16_t)values[0], (uint16_t)values[1], (uint32_t)values[2] };
    uacpi_object_unref(object);
}

static void lpss_release(device_t *device) { kfree(device); }

static lpss_t *lpss_create(const lpss_variant_t *variant, uint64_t physical, uint64_t size) {
    lpss_t *lpss = kmalloc(sizeof(lpss_t));
    if (!lpss) return NULL;
    memset(lpss, 0, sizeof(lpss_t));
    lpss->controller.registers = vmm_map_mmio(physical, size);
    if (!lpss->controller.registers) {
        kfree(lpss);
        return NULL;
    }
    lpss->variant = variant;
    lpss->physical = physical;
    lpss->private_registers = lpss->controller.registers + variant->private_offset;
    lpss->controller.interrupt_wait = (wait_queue_t)WAIT_QUEUE_INITIALIZER;
    lpss->controller.reset = lpss_reset;
    lpss->controller.adapter.name = "Synopsys DesignWare I2C adapter";
    lpss->controller.adapter.transfer = designware_transfer;
    lpss->controller.adapter.device.release = lpss_release;
    lpss->vector = -1;
    return lpss;
}

static void lpss_destroy(lpss_t *lpss) {
    vmm_unmap_mmio(lpss->controller.registers);
    kfree(lpss);
}

/* Firmware timings and the bus speed come from the controller's namespace node. */
static int lpss_controller_start(lpss_t *lpss, void *node, uint32_t clock_kilohertz) {
    designware_controller_t *controller = &lpss->controller;
    controller->adapter.acpi_node = node;
    controller->clock_kilohertz = clock_kilohertz;
    controller->bus_hertz = i2c_acpi_bus_speed(node);
    firmware_timing(node, "SSCN", &controller->standard);
    firmware_timing(node, "FMCN", &controller->fast);
    int result = designware_initialize(controller);
    if (result == 0) context_save(lpss);
    return result;
}

static void controller_log(const lpss_t *lpss, const device_t *device) {
    const designware_controller_t *controller = &lpss->controller;
    serial_puts("[I2C] ");
    serial_puts(controller->adapter.device.name);
    serial_puts(": Intel LPSS DesignWare controller ");
    serial_puts(device->name);
    if (lpss->pci) {
        serial_puts(" (8086:");
        serial_put_hex(lpss->pci->device_id, PCI_ID_HEX_DIGITS);
        serial_puts(")");
    }
    serial_puts(", version 0x");
    serial_put_hex(controller->version, VERSION_HEX_DIGITS);
    serial_puts(", FIFO ");
    serial_put_decimal(controller->transmit_depth);
    serial_puts("/");
    serial_put_decimal(controller->receive_depth);
    serial_puts(", ");
    serial_put_decimal(controller->mode_hertz / HERTZ_PER_KILOHERTZ);
    serial_puts(" kHz\n");
}

static void absent_log(const device_t *device, uint64_t physical) {
    serial_puts("[I2C] ");
    serial_puts(device->name);
    serial_puts(": no DesignWare I2C controller answers at 0x");
    serial_put_hex(physical, ADDRESS_HEX_DIGITS);
    serial_puts("\n");
}

static int lpss_adapter_add(lpss_t *lpss, device_t *device) {
    int result = i2c_adapter_register(&lpss->controller.adapter, device);
    if (result < 0) return result;
    device->driver_data = lpss;
    controller_log(lpss, device);
    return 0;
}

/* ── PCI (Skylake and later): the clock in kHz is the ID entry's data (Linux intel-lpss-pci.c) ── */

#define SUNRISE_POINT_KILOHERTZ 120000
#define BROXTON_KILOHERTZ       133000
#define CANNON_LAKE_KILOHERTZ   216000
#define ELKHART_LAKE_KILOHERTZ  100000
#define LPSS(device, kilohertz) PCI_DEVICE_ENTRY_DATA(0x8086, (device), (kilohertz))
#define LPSS_SIX(first, second, third, fourth, fifth, sixth, kilohertz) \
    LPSS(first, kilohertz), LPSS(second, kilohertz), LPSS(third, kilohertz), LPSS(fourth, kilohertz), LPSS(fifth, kilohertz), LPSS(sixth, kilohertz)

static const pci_device_id_t lpss_pci_identifiers[] = {
    LPSS_SIX(0x02c5, 0x02c6, 0x02e8, 0x02e9, 0x02ea, 0x02eb, CANNON_LAKE_KILOHERTZ),     // Comet Lake LP
    LPSS(0x06e8, CANNON_LAKE_KILOHERTZ), LPSS(0x06e9, CANNON_LAKE_KILOHERTZ),           // Comet Lake H
    LPSS(0x06ea, CANNON_LAKE_KILOHERTZ), LPSS(0x06eb, CANNON_LAKE_KILOHERTZ),
    LPSS_SIX(0x0aac, 0x0aae, 0x0ab0, 0x0ab2, 0x0ab4, 0x0ab6, BROXTON_KILOHERTZ),        // Broxton A
    LPSS(0x0ab8, BROXTON_KILOHERTZ), LPSS(0x0aba, BROXTON_KILOHERTZ),
    LPSS_SIX(0x1aac, 0x1aae, 0x1ab0, 0x1ab2, 0x1ab4, 0x1ab6, BROXTON_KILOHERTZ),        // Broxton B
    LPSS(0x1ab8, BROXTON_KILOHERTZ), LPSS(0x1aba, BROXTON_KILOHERTZ),
    LPSS_SIX(0x31ac, 0x31ae, 0x31b0, 0x31b2, 0x31b4, 0x31b6, BROXTON_KILOHERTZ),        // Gemini Lake
    LPSS(0x31b8, BROXTON_KILOHERTZ), LPSS(0x31ba, BROXTON_KILOHERTZ),
    LPSS_SIX(0x34c5, 0x34c6, 0x34e8, 0x34e9, 0x34ea, 0x34eb, BROXTON_KILOHERTZ),        // Ice Lake LP
    LPSS_SIX(0x43ad, 0x43ae, 0x43d8, 0x43e8, 0x43e9, 0x43ea, BROXTON_KILOHERTZ),        // Tiger Lake H
    LPSS(0x43eb, BROXTON_KILOHERTZ),
    LPSS_SIX(0x4b44, 0x4b45, 0x4b4b, 0x4b4c, 0x4b78, 0x4b79, ELKHART_LAKE_KILOHERTZ),   // Elkhart Lake
    LPSS(0x4b7a, ELKHART_LAKE_KILOHERTZ), LPSS(0x4b7b, ELKHART_LAKE_KILOHERTZ),
    LPSS_SIX(0x4d50, 0x4d51, 0x4d78, 0x4d79, 0x4d7a, 0x4d7b, ELKHART_LAKE_KILOHERTZ),   // Wildcat Lake
    LPSS_SIX(0x4dc5, 0x4dc6, 0x4de8, 0x4de9, 0x4dea, 0x4deb, BROXTON_KILOHERTZ),        // Jasper Lake
    LPSS_SIX(0x51c5, 0x51c6, 0x51d8, 0x51d9, 0x51e8, 0x51e9, BROXTON_KILOHERTZ),        // Alder Lake P
    LPSS(0x51ea, BROXTON_KILOHERTZ), LPSS(0x51eb, BROXTON_KILOHERTZ),
    LPSS_SIX(0x54c5, 0x54c6, 0x54e8, 0x54e9, 0x54ea, 0x54eb, BROXTON_KILOHERTZ),        // Alder Lake M
    LPSS_SIX(0x5aac, 0x5aae, 0x5ab0, 0x5ab2, 0x5ab4, 0x5ab6, BROXTON_KILOHERTZ),        // Apollo Lake
    LPSS(0x5ab8, BROXTON_KILOHERTZ), LPSS(0x5aba, BROXTON_KILOHERTZ),
    LPSS_SIX(0x7750, 0x7751, 0x7778, 0x7779, 0x777a, 0x777b, BROXTON_KILOHERTZ),        // Arrow Lake H
    LPSS_SIX(0x7a4c, 0x7a4d, 0x7a4e, 0x7a4f, 0x7a7c, 0x7a7d, BROXTON_KILOHERTZ),        // Raptor Lake S
    LPSS_SIX(0x7acc, 0x7acd, 0x7ace, 0x7acf, 0x7afc, 0x7afd, BROXTON_KILOHERTZ),        // Alder Lake S
    LPSS_SIX(0x7e50, 0x7e51, 0x7e78, 0x7e79, 0x7e7a, 0x7e7b, BROXTON_KILOHERTZ),        // Meteor Lake P
    LPSS_SIX(0x7f4c, 0x7f4d, 0x7f4e, 0x7f4f, 0x7f7a, 0x7f7b, BROXTON_KILOHERTZ),        // Meteor Lake S
    LPSS_SIX(0x98c5, 0x98c6, 0x98e8, 0x98e9, 0x98ea, 0x98eb, BROXTON_KILOHERTZ),        // Lakefield
    LPSS_SIX(0x9d60, 0x9d61, 0x9d62, 0x9d63, 0x9d64, 0x9d65, SUNRISE_POINT_KILOHERTZ),  // Sunrise Point LP
    LPSS_SIX(0x9dc5, 0x9dc6, 0x9de8, 0x9de9, 0x9dea, 0x9deb, CANNON_LAKE_KILOHERTZ),    // Cannon Lake LP
    LPSS_SIX(0xa0c5, 0xa0c6, 0xa0d8, 0xa0d9, 0xa0e8, 0xa0e9, SUNRISE_POINT_KILOHERTZ),  // Tiger Lake LP
    LPSS(0xa0ea, SUNRISE_POINT_KILOHERTZ), LPSS(0xa0eb, SUNRISE_POINT_KILOHERTZ),
    LPSS(0xa160, SUNRISE_POINT_KILOHERTZ), LPSS(0xa161, SUNRISE_POINT_KILOHERTZ),       // Sunrise Point H
    LPSS(0xa162, SUNRISE_POINT_KILOHERTZ),
    LPSS(0xa2e0, SUNRISE_POINT_KILOHERTZ), LPSS(0xa2e1, SUNRISE_POINT_KILOHERTZ),       // Kaby Lake H
    LPSS(0xa2e2, SUNRISE_POINT_KILOHERTZ), LPSS(0xa2e3, SUNRISE_POINT_KILOHERTZ),
    LPSS(0xa368, CANNON_LAKE_KILOHERTZ), LPSS(0xa369, CANNON_LAKE_KILOHERTZ),           // Cannon Lake H
    LPSS(0xa36a, CANNON_LAKE_KILOHERTZ), LPSS(0xa36b, CANNON_LAKE_KILOHERTZ),
    LPSS(0xa3e0, SUNRISE_POINT_KILOHERTZ), LPSS(0xa3e1, SUNRISE_POINT_KILOHERTZ),       // Comet Lake V
    LPSS(0xa3e2, SUNRISE_POINT_KILOHERTZ), LPSS(0xa3e3, SUNRISE_POINT_KILOHERTZ),
    LPSS_SIX(0xa850, 0xa851, 0xa878, 0xa879, 0xa87a, 0xa87b, ELKHART_LAKE_KILOHERTZ),   // Lunar Lake M
    LPSS_SIX(0xe350, 0xe351, 0xe378, 0xe379, 0xe37a, 0xe37b, ELKHART_LAKE_KILOHERTZ),   // Panther Lake H
    LPSS_SIX(0xe450, 0xe451, 0xe478, 0xe479, 0xe47a, 0xe47b, ELKHART_LAKE_KILOHERTZ),   // Panther Lake P
    PCI_TABLE_END
};

static int lpss_pci_probe(device_t *device) {
    const pci_device_t *pci = pci_device_of(device);
    pci_bar_t bar;
    if (!pci_read_bar(pci, 0, &bar) || bar.is_io_space) return -ENODEV;
    lpss_t *lpss = lpss_create(&pci_variant, bar.address, bar.size);
    if (!lpss) return -ENOMEM;
    lpss->pci = pci;
    pci_enable(pci, PCI_COMMAND_MEMORY_SPACE);
    lpss_pci_start(lpss);
    if (lpss_controller_start(lpss, acpi_pci_device_node(pci), (uint32_t)pci_match_of(device)->driver_data) < 0) {
        absent_log(device, bar.address);
        lpss_destroy(lpss);
        return -ENODEV;
    }
    if (pci_attach_interrupt(pci, designware_interrupt, lpss) == PCI_INTERRUPT_NONE) {
        lpss_destroy(lpss);
        return -EIO;
    }
    int result = lpss_adapter_add(lpss, device);
    if (result < 0) {
        pci_detach_interrupt(pci, designware_interrupt, lpss);
        lpss_destroy(lpss);
    }
    return result;
}

/* The adapter's release frees the LPSS state once its device and clients are gone. */
static void lpss_pci_remove(device_t *device) {
    lpss_t *lpss = device->driver_data;
    designware_stop(&lpss->controller);
    pci_detach_interrupt(lpss->pci, designware_interrupt, lpss);
    private_write(lpss, LPSS_RESETS, 0);
    vmm_unmap_mmio(lpss->controller.registers);
    i2c_adapter_unregister(&lpss->controller.adapter);
}

static void lpss_shutdown(device_t *device) {
    lpss_t *lpss = device->driver_data;
    designware_stop(&lpss->controller);
}

/* Linux intel_lpss_suspend: save the private registers, then hold the function in reset. */
static int lpss_suspend(device_t *device) {
    lpss_t *lpss = device->driver_data;
    designware_suspend(&lpss->controller);
    context_save(lpss);
    private_write(lpss, LPSS_RESETS, 0);
    return 0;
}

static int lpss_resume(device_t *device) {
    lpss_t *lpss = device->driver_data;
    return designware_resume(&lpss->controller);
}

static const device_power_operations_t lpss_power = { .suspend = lpss_suspend, .resume = lpss_resume };

static device_driver_t lpss_pci_driver = {
    .name = "intel-lpss-i2c", .bus = &pci_bus_type, .identifiers = lpss_pci_identifiers,
    .probe = lpss_pci_probe, .remove = lpss_pci_remove, .shutdown = lpss_shutdown, .power = &lpss_power,
};

/* ── ACPI (Haswell and Broadwell ULT in ACPI mode): memory and interrupt from _CRS ── */

static const char *const lpss_acpi_identifiers[] = { "INT33C2", "INT33C3", "INT3432", "INT3433", NULL };

typedef struct {
    uint64_t        physical;
    uint64_t        size;
    io_apic_line_t  line;
    int             has_line;
} acpi_resources_t;

static uacpi_iteration_decision acpi_resource_visit(void *user, uacpi_resource *resource) {
    acpi_resources_t *found = user;
    if (resource->type == UACPI_RESOURCE_TYPE_FIXED_MEMORY32 && !found->physical) {
        found->physical = resource->fixed_memory32.address;
        found->size = resource->fixed_memory32.length;
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && resource->extended_irq.num_irqs && !found->has_line) {
        found->line.global_interrupt = resource->extended_irq.irqs[0];
        found->line.level_triggered = resource->extended_irq.triggering == UACPI_TRIGGERING_LEVEL;
        found->line.active_low = resource->extended_irq.polarity == UACPI_POLARITY_ACTIVE_LOW;
        found->has_line = 1;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void lpss_acpi_interrupt_release(lpss_t *lpss) {
    io_apic_mask_line(&lpss->line);
    idt_register_handler((uint8_t)lpss->vector, NULL, NULL);
}

static int lpss_acpi_attach(lpss_t *lpss, device_t *device) {
    lpss->vector = idt_allocate_vector(designware_interrupt, lpss);
    if (lpss->vector < 0) return -EBUSY;
    io_apic_route_line(&lpss->line, (uint8_t)lpss->vector);
    int result = lpss_adapter_add(lpss, device);
    if (result < 0) lpss_acpi_interrupt_release(lpss);
    return result;
}

static int lpss_acpi_probe(device_t *device) {
    uacpi_namespace_node *node = acpi_bus_node(device);
    uacpi_u32 status = 0;
    if (uacpi_eval_sta(node, &status) != UACPI_STATUS_OK || !(status & ACPI_STA_RESULT_DEVICE_PRESENT)) return -ENODEV;
    acpi_resources_t found;
    memset(&found, 0, sizeof(found));
    uacpi_for_each_device_resource(node, "_CRS", acpi_resource_visit, &found);
    if (!found.physical || found.size < LPSS_ACPI_PRIVATE_OFFSET + LPSS_ACPI_PRIVATE_COUNT * REGISTER_BYTES || !found.has_line) return -ENODEV;
    lpss_t *lpss = lpss_create(&acpi_variant, found.physical, found.size);
    if (!lpss) return -ENOMEM;
    lpss->line = found.line;
    lpss_acpi_start(lpss);
    if (lpss_controller_start(lpss, node, ACPI_LPSS_CLOCK_KILOHERTZ) < 0) {
        absent_log(device, found.physical);
        lpss_destroy(lpss);
        return -ENODEV;
    }
    int result = lpss_acpi_attach(lpss, device);
    if (result < 0) lpss_destroy(lpss);
    return result;
}

static void lpss_acpi_remove(device_t *device) {
    lpss_t *lpss = device->driver_data;
    designware_stop(&lpss->controller);
    lpss_acpi_interrupt_release(lpss);
    vmm_unmap_mmio(lpss->controller.registers);
    i2c_adapter_unregister(&lpss->controller.adapter);
}

static device_driver_t lpss_acpi_driver = {
    .name = "i2c_designware", .bus = &acpi_bus_type, .identifiers = lpss_acpi_identifiers,
    .probe = lpss_acpi_probe, .remove = lpss_acpi_remove, .shutdown = lpss_shutdown, .power = &lpss_power,
};

void intel_lpss_initialize(void) {
    driver_register(&lpss_pci_driver);
    driver_register(&lpss_acpi_driver);
}
