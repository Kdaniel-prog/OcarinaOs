/* kernel/hal/bus/pci_bus.c — the PCI bus in the driver model: devices, ID matching, sysfs attributes, uevents, config save/restore and D-states. */
#include "pci.h"
#include "hal/cpu/poll.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define EIO 5
#define ENOMEM 12
#define ENODEV 19

#define PCI_DOMAIN                  0
#define PCI_OFFSET_SUBSYSTEM_VENDOR 0x2C
#define PCI_OFFSET_SUBSYSTEM_ID     0x2E
#define PCI_OFFSET_BAR0             0x10
#define PCI_OFFSET_COMMAND          0x04
#define PCI_HEADER_DWORDS           16
#define PCI_OFFSET_HEADER_TYPE      0x0E
#define PCI_HEADER_LAYOUT_MASK      0x7F
#define PCI_HEADER_BRIDGE           1
#define PCI_BRIDGE_BAR_COUNT        2
#define PCI_BAR_COUNT               6
#define PCI_LEGACY_CONFIGURATION    256
#define PCI_ROM_AND_BARS            7        /* resource lines of a type 0 function (Linux PCI_BRIDGE_RESOURCES) */
#define PCI_BAR_PREFETCHABLE        0x8
#define HEX_DIGITS_BYTE             2
#define HEX_DIGITS_WORD             4
#define HEX_DIGITS_CLASS            6
#define HEX_DIGITS_ID               8
#define HEX_DIGITS_RESOURCE         16

/* Linux IORESOURCE_* flags as /sys/bus/pci/devices/<slot>/resource prints them. */
#define IORESOURCE_IO               0x00000100u
#define IORESOURCE_MEM              0x00000200u
#define IORESOURCE_PREFETCH         0x00002000u
#define IORESOURCE_SIZEALIGN        0x00040000u
#define IORESOURCE_MEM_64           0x00100000u
#define PCI_BAR_MEMORY_TYPE_64      0x4

#define PCI_CAPABILITY_POWER        0x01
#define PCI_POWER_CONTROL_OFFSET    4
#define PCI_POWER_PME_STATUS        0x8000   /* Write one to clear. */
#define PCI_POWER_STATE_MASK        0x3
#define PCI_POWER_STATE_D0          0
#define PCI_POWER_STATE_D3_HOT      3
#define PCI_D3_HOT_DELAY_MILLISECONDS 10    /* PCI PM 1.2: D3hot to D0 recovery time */
#define MSI_CONTROL_64_BIT          0x0080
#define MSI_SAVED_DWORDS            4        /* control, address low, address high or data, data */
#define MSIX_ENTRY_DWORDS           4

/* Configuration a D3hot round trip may lose (Linux pci_save_state subset). */
typedef struct {
    uint32_t  header[PCI_HEADER_DWORDS];
    uint32_t  msi[MSI_SAVED_DWORDS];
    uint16_t  msix_control;
    uint16_t  msix_entry_count;
    uint32_t *msix_entries;
    uint8_t   entered_d3_hot;
} pci_saved_state_t;

/* One line of the resource file: start, end and IORESOURCE flags (all 0 for an unused BAR). */
typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t flags;
} pci_resource_t;

typedef struct {
    device_t           device;
    pci_saved_state_t  saved;
    pci_resource_t     resources[PCI_BAR_COUNT];
} pci_function_t;

typedef struct pci_root {
    device_t          device;
    uint8_t           bus;
    struct pci_root  *next;
} pci_root_t;

static pci_root_t *roots;

/* ── Matching and uevents ────────────────────────────────────────────── */

static uint32_t class_value_of(const pci_device_t *device) {
    return (uint32_t)device->class_code << 16 | (uint32_t)device->subclass << 8 | device->programming_interface;
}

static int identifier_matches(const pci_device_id_t *entry, const pci_device_t *device) {
    return (entry->vendor_id == PCI_ANY_ID || entry->vendor_id == device->vendor_id) &&
           (entry->device_id == PCI_ANY_ID || entry->device_id == device->device_id) &&
           ((class_value_of(device) ^ entry->class_value) & entry->class_mask) == 0;
}

static const void *pci_match(const device_t *device, const device_driver_t *driver) {
    for (const pci_device_id_t *entry = driver->identifiers; entry->vendor_id || entry->class_mask; entry++)
        if (identifier_matches(entry, pci_device_of(device))) return entry;
    return NULL;
}

static void slot_name(const pci_device_t *device, text_t *text) {
    text_append_hex(text, PCI_DOMAIN, HEX_DIGITS_WORD, 0);
    text_append(text, ":");
    text_append_hex(text, device->bus, HEX_DIGITS_BYTE, 0);
    text_append(text, ":");
    text_append_hex(text, device->device, HEX_DIGITS_BYTE, 0);
    text_append(text, ".");
    text_append_decimal(text, device->function);
}

static void id_pair(text_t *text, uint16_t first, uint16_t second, int digits) {
    text_append_hex(text, first, digits, 1);
    text_append(text, digits == HEX_DIGITS_WORD ? ":" : "");
    text_append_hex(text, second, digits, 1);
}

/* Same keys and formats as Linux pci_uevent (drivers/pci/pci-driver.c). */
static void pci_uevent(const device_t *device, text_t *environment) {
    const pci_device_t *pci = pci_device_of(device);
    uint16_t subsystem_vendor = pci_configuration_read16(pci, PCI_OFFSET_SUBSYSTEM_VENDOR);
    uint16_t subsystem_id = pci_configuration_read16(pci, PCI_OFFSET_SUBSYSTEM_ID);
    text_append(environment, "PCI_CLASS=");
    text_append_hex_short(environment, class_value_of(pci), 1);
    text_append(environment, "\nPCI_ID=");
    id_pair(environment, pci->vendor_id, pci->device_id, HEX_DIGITS_WORD);
    text_append(environment, "\nPCI_SUBSYS_ID=");
    id_pair(environment, subsystem_vendor, subsystem_id, HEX_DIGITS_WORD);
    text_append(environment, "\nPCI_SLOT_NAME=");
    slot_name(pci, environment);
    text_append(environment, "\nMODALIAS=pci:v");
    text_append_hex(environment, pci->vendor_id, HEX_DIGITS_ID, 1);
    text_append(environment, "d");
    text_append_hex(environment, pci->device_id, HEX_DIGITS_ID, 1);
    text_append(environment, "sv");
    text_append_hex(environment, subsystem_vendor, HEX_DIGITS_ID, 1);
    text_append(environment, "sd");
    text_append_hex(environment, subsystem_id, HEX_DIGITS_ID, 1);
    text_append(environment, "bc");
    text_append_hex(environment, pci->class_code, HEX_DIGITS_BYTE, 1);
    text_append(environment, "sc");
    text_append_hex(environment, pci->subclass, HEX_DIGITS_BYTE, 1);
    text_append(environment, "i");
    text_append_hex(environment, pci->programming_interface, HEX_DIGITS_BYTE, 1);
    text_append(environment, "\n");
}

/* ── sysfs attributes (drivers/pci/pci-sysfs.c formats) ─────────────── */

static int hex_line(text_t *text, uint64_t value, int digits) {
    text_append(text, "0x");
    text_append_hex(text, value, digits, 0);
    text_append(text, "\n");
    return 0;
}

static int vendor_show(void *object, text_t *text) { return hex_line(text, pci_device_of(object)->vendor_id, HEX_DIGITS_WORD); }
static int device_show(void *object, text_t *text) { return hex_line(text, pci_device_of(object)->device_id, HEX_DIGITS_WORD); }
static int revision_show(void *object, text_t *text) { return hex_line(text, pci_device_of(object)->revision, HEX_DIGITS_BYTE); }
static int class_show(void *object, text_t *text) { return hex_line(text, class_value_of(pci_device_of(object)), HEX_DIGITS_CLASS); }

static int subsystem_vendor_show(void *object, text_t *text) {
    return hex_line(text, pci_configuration_read16(pci_device_of(object), PCI_OFFSET_SUBSYSTEM_VENDOR), HEX_DIGITS_WORD);
}

static int subsystem_device_show(void *object, text_t *text) {
    return hex_line(text, pci_configuration_read16(pci_device_of(object), PCI_OFFSET_SUBSYSTEM_ID), HEX_DIGITS_WORD);
}

/* Binary: the first 256 bytes of configuration space, as Linux shows them to every user. */
static int config_show(void *object, text_t *text) {
    for (uint16_t offset = 0; offset < PCI_LEGACY_CONFIGURATION; offset++)
        text_append_character(text, (char)pci_configuration_read8(pci_device_of(object), offset));
    return 0;
}

static void resource_line(text_t *text, uint64_t start, uint64_t end, uint64_t flags) {
    text_append(text, "0x");
    text_append_hex(text, start, HEX_DIGITS_RESOURCE, 0);
    text_append(text, " 0x");
    text_append_hex(text, end, HEX_DIGITS_RESOURCE, 0);
    text_append(text, " 0x");
    text_append_hex(text, flags, HEX_DIGITS_RESOURCE, 0);
    text_append(text, "\n");
}

static int resource_show(void *object, text_t *text) {
    const pci_function_t *function = object;
    for (int line = 0; line < PCI_ROM_AND_BARS; line++) {
        pci_resource_t empty = { 0, 0, 0 };
        const pci_resource_t *resource = line < PCI_BAR_COUNT ? &function->resources[line] : &empty;
        resource_line(text, resource->start, resource->end, resource->flags);
    }
    return 0;
}

/* Sizes the BARs once with decoding off, as Linux pci_read_bases does, so reading the file never disturbs the device. */
static void resources_read(pci_function_t *function, const pci_device_t *pci) {
    uint16_t command = pci_configuration_read16(pci, PCI_OFFSET_COMMAND);
    pci_configuration_write16(pci, PCI_OFFSET_COMMAND, (uint16_t)(command & ~(PCI_COMMAND_IO_SPACE | PCI_COMMAND_MEMORY_SPACE)));
    int bar_count = (pci_configuration_read8(pci, PCI_OFFSET_HEADER_TYPE) & PCI_HEADER_LAYOUT_MASK) == PCI_HEADER_BRIDGE
                    ? PCI_BRIDGE_BAR_COUNT : PCI_BAR_COUNT;
    for (int bar_index = 0; bar_index < bar_count; bar_index++) {
        pci_bar_t bar;
        uint32_t raw = pci_configuration_read32(pci, (uint16_t)(PCI_OFFSET_BAR0 + bar_index * 4));
        if (!pci_read_bar(pci, bar_index, &bar) || !bar.size) continue;
        pci_resource_t *resource = &function->resources[bar_index];
        resource->start = bar.address;
        resource->end = bar.address + bar.size - 1;
        resource->flags = (bar.is_io_space ? IORESOURCE_IO : IORESOURCE_MEM) | IORESOURCE_SIZEALIGN;
        if (bar.is_64_bit) resource->flags |= IORESOURCE_MEM_64 | PCI_BAR_MEMORY_TYPE_64;
        if (!bar.is_io_space && (raw & PCI_BAR_PREFETCHABLE)) resource->flags |= IORESOURCE_PREFETCH | PCI_BAR_PREFETCHABLE;
        if (bar.is_64_bit) bar_index++;
    }
    pci_configuration_write16(pci, PCI_OFFSET_COMMAND, command);
}

static const device_attribute_t vendor_attribute = { "vendor", SYSFS_READ_ONLY, vendor_show, NULL };
static const device_attribute_t device_attribute = { "device", SYSFS_READ_ONLY, device_show, NULL };
static const device_attribute_t subsystem_vendor_attribute = { "subsystem_vendor", SYSFS_READ_ONLY, subsystem_vendor_show, NULL };
static const device_attribute_t subsystem_device_attribute = { "subsystem_device", SYSFS_READ_ONLY, subsystem_device_show, NULL };
static const device_attribute_t revision_attribute = { "revision", SYSFS_READ_ONLY, revision_show, NULL };
static const device_attribute_t class_attribute = { "class", SYSFS_READ_ONLY, class_show, NULL };
static const device_attribute_t config_attribute = { "config", SYSFS_READ_ONLY, config_show, NULL };
static const device_attribute_t resource_attribute = { "resource", SYSFS_READ_ONLY, resource_show, NULL };

static const device_attribute_t *const pci_attributes[] = {
    &vendor_attribute, &device_attribute, &subsystem_vendor_attribute, &subsystem_device_attribute,
    &revision_attribute, &class_attribute, &config_attribute, &resource_attribute, NULL,
};

/* ── Power: configuration save/restore and D3hot (Linux pci_save_state, pci_set_power_state) ── */

static void msi_save(const pci_device_t *pci, pci_saved_state_t *saved) {
    uint8_t capability = pci_find_capability(pci, PCI_CAPABILITY_MSI, 0);
    for (int index = 0; capability && index < MSI_SAVED_DWORDS; index++)
        saved->msi[index] = pci_configuration_read32(pci, (uint16_t)(capability + 4 * index));
}

static void msi_restore(const pci_device_t *pci, const pci_saved_state_t *saved) {
    uint8_t capability = pci_find_capability(pci, PCI_CAPABILITY_MSI, 0);
    if (!capability) return;
    int dwords = (saved->msi[0] >> 16) & MSI_CONTROL_64_BIT ? MSI_SAVED_DWORDS : MSI_SAVED_DWORDS - 1;
    for (int index = dwords - 1; index >= 1; index--)
        pci_configuration_write32(pci, (uint16_t)(capability + 4 * index), saved->msi[index]);
    pci_configuration_write16(pci, (uint16_t)(capability + 2), (uint16_t)(saved->msi[0] >> 16));
}

static int msix_save(const pci_device_t *pci, pci_saved_state_t *saved) {
    uint8_t capability = pci_find_capability(pci, PCI_CAPABILITY_MSIX, 0);
    volatile uint32_t *table = pci_msix_table_mapped(pci);
    if (!capability || !table) return 1;
    saved->msix_control = pci_configuration_read16(pci, (uint16_t)(capability + 2));
    saved->msix_entry_count = pci_msix_table_size(pci);
    saved->msix_entries = kmalloc((uint64_t)saved->msix_entry_count * MSIX_ENTRY_DWORDS * sizeof(uint32_t));
    if (!saved->msix_entries) return 0;
    for (uint32_t index = 0; index < (uint32_t)saved->msix_entry_count * MSIX_ENTRY_DWORDS; index++)
        saved->msix_entries[index] = table[index];
    return 1;
}

static int msix_restore(const pci_device_t *pci, pci_saved_state_t *saved) {
    uint8_t capability = pci_find_capability(pci, PCI_CAPABILITY_MSIX, 0);
    volatile uint32_t *table = pci_msix_table_mapped(pci);
    if (!saved->msix_entries) return 0;
    if (!capability || !table || pci_msix_table_size(pci) != saved->msix_entry_count) return -EIO;
    for (uint32_t index = 0; index < (uint32_t)saved->msix_entry_count * MSIX_ENTRY_DWORDS; index++)
        table[index] = saved->msix_entries[index];
    pci_configuration_write16(pci, (uint16_t)(capability + 2), saved->msix_control);
    return 0;
}

static int set_power_state(const pci_device_t *pci, uint8_t capability, uint16_t state) {
    if (capability < PCI_HEADER_DWORDS * 4 || capability + PCI_POWER_CONTROL_OFFSET + 2 > PCI_LEGACY_CONFIGURATION)
        return 0;
    uint16_t offset = (uint16_t)(capability + PCI_POWER_CONTROL_OFFSET);
    uint16_t control = pci_configuration_read16(pci, offset);
    if (control == UINT16_MAX) return 0;
    control &= ~(PCI_POWER_STATE_MASK | PCI_POWER_PME_STATUS);
    pci_configuration_write16(pci, offset, (uint16_t)(control | state));
    if (state == PCI_POWER_STATE_D0) sched_sleep_until(tick_count + SLEEP_TICKS_FROM_MILLISECONDS(PCI_D3_HOT_DELAY_MILLISECONDS));
    control = pci_configuration_read16(pci, offset);
    return control != UINT16_MAX && (control & PCI_POWER_STATE_MASK) == state;
}

/* D3hot only for a bound driver that can bring the device back (it has resume) and no wake source; others keep power and state. */
static int pci_suspend(device_t *device) {
    pci_function_t *function = (pci_function_t *)device;
    const pci_device_t *pci = pci_device_of(device);
    for (int index = 0; index < PCI_HEADER_DWORDS; index++)
        function->saved.header[index] = pci_configuration_read32(pci, (uint16_t)(index * 4));
    if (function->saved.header[0] != ((uint32_t)pci->device_id << 16 | pci->vendor_id)) return -ENODEV;
    msi_save(pci, &function->saved);
    if (!msix_save(pci, &function->saved)) return -ENOMEM;
    uint8_t power = pci_find_capability(pci, PCI_CAPABILITY_POWER, 0);
    int driver_resumes = device->driver && device->driver->power && device->driver->power->resume && !device->wakeup_armed;
    function->saved.entered_d3_hot = power && driver_resumes && set_power_state(pci, power, PCI_POWER_STATE_D3_HOT);
    if (function->saved.entered_d3_hot) { serial_puts("[PM] "); serial_puts(device->name); serial_puts(" entered D3hot\n"); }
    return 0;
}

/* Restore BARs before enabling memory decoding. Never replay the write-one-to-clear PCI status word. */
static int restore_configuration(const pci_device_t *pci, pci_saved_state_t *saved) {
    if (pci_configuration_read32(pci, 0) != saved->header[0]) return -ENODEV;
    if (saved->entered_d3_hot) {
        uint8_t power = pci_find_capability(pci, PCI_CAPABILITY_POWER, 0);
        if (!set_power_state(pci, power, PCI_POWER_STATE_D0)) return -EIO;
        if (pci_configuration_read32(pci, 0) != saved->header[0]) return -ENODEV;
    }
    for (int index = PCI_HEADER_DWORDS - 1; index > PCI_OFFSET_COMMAND / 4; index--)
        if (pci_configuration_read32(pci, (uint16_t)(index * 4)) != saved->header[index])
            pci_configuration_write32(pci, (uint16_t)(index * 4), saved->header[index]);
    uint16_t command = (uint16_t)saved->header[PCI_OFFSET_COMMAND / 4];
    pci_configuration_write16(pci, PCI_OFFSET_COMMAND, command & ~PCI_COMMAND_BUS_MASTER);   // the MSI-X table is in a BAR
    msi_restore(pci, saved);
    int result = msix_restore(pci, saved);
    if (!result) pci_configuration_write16(pci, PCI_OFFSET_COMMAND, command);
    return result;
}

static int pci_resume(device_t *device) {
    pci_function_t *function = (pci_function_t *)device;
    pci_saved_state_t *saved = &function->saved;
    int result = restore_configuration(pci_device_of(device), saved);
    if (saved->msix_entries) kfree(saved->msix_entries);
    saved->msix_entries = NULL;
    saved->entered_d3_hot = 0;
    return result;
}

static const device_power_operations_t pci_power = { .suspend = pci_suspend, .resume = pci_resume };

/* Like Linux's kexec path: the device must not touch memory after its driver stopped it. */
static void pci_shutdown(device_t *device) { pci_disable_bus_mastering(pci_device_of(device)); }

bus_type_t pci_bus_type = {
    .name = "pci", .match = pci_match, .uevent = pci_uevent, .power = &pci_power, .shutdown = pci_shutdown, .device_attributes = pci_attributes,
};

/* ── Devices ─────────────────────────────────────────────────────────── */

/* pci0000:<bus>: the host bridge's root device for one root bus. */
static device_t *root_device(uint8_t bus) {
    for (pci_root_t *root = roots; root; root = root->next)
        if (root->bus == bus) return &root->device;
    pci_root_t *root = kmalloc(sizeof(pci_root_t));
    if (!root) return NULL;
    memset(root, 0, sizeof(pci_root_t));
    root->bus = bus;
    text_t name = TEXT_INITIALIZER(root->device.name);
    text_append(&name, "pci");
    text_append_hex(&name, PCI_DOMAIN, HEX_DIGITS_WORD, 0);
    text_append(&name, ":");
    text_append_hex(&name, bus, HEX_DIGITS_BYTE, 0);
    root->next = roots;
    roots = root;
    device_add(&root->device);
    return &root->device;
}

void pci_bus_add_devices(void) {
    if (!bus_register(&pci_bus_type)) serial_puts("[PCI] /sys/bus/pci not created\n");
    for (int index = 0; index < pci_device_count(); index++) {
        pci_device_t *pci = (pci_device_t *)pci_device_at(index);
        pci_function_t *function = kmalloc(sizeof(pci_function_t));
        if (!function) { serial_puts("[PCI] out of memory for the device tree\n"); return; }
        memset(function, 0, sizeof(pci_function_t));
        text_t name = TEXT_INITIALIZER(function->device.name);
        slot_name(pci, &name);
        resources_read(function, pci);
        function->device.parent = pci->parent_bridge ? pci->parent_bridge->driver_model_device : root_device(pci->bus);
        function->device.bus = &pci_bus_type;
        function->device.bus_data = pci;
        pci->driver_model_device = &function->device;
        device_add(&function->device);
    }
}
