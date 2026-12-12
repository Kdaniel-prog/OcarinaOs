/* hal/bus/pci.c — PCI enumeration and configuration access through ports 0xCF8/0xCFC (ECAM: docs/hardware.md). */
#include "pci.h"
#include "cpu/port_io.h"
#include "platform/serial.h"
#include <stddef.h>

#define PCI_CONFIGURATION_ADDRESS_PORT 0xCF8
#define PCI_CONFIGURATION_DATA_PORT    0xCFC
#define PCI_ENABLE_BIT                 0x80000000u
#define PCI_MAXIMUM_DEVICES            64
#define PCI_BUS_COUNT                  256
#define PCI_SLOTS_PER_BUS              32
#define PCI_FUNCTIONS_PER_SLOT         8
#define PCI_VENDOR_NONE                0xFFFF
#define PCI_HEADER_MULTIFUNCTION       0x80
#define PCI_STATUS_CAPABILITY_LIST     0x0010

#define PCI_OFFSET_VENDOR_DEVICE   0x00
#define PCI_OFFSET_COMMAND         0x04
#define PCI_OFFSET_STATUS          0x06
#define PCI_OFFSET_CLASS_REVISION  0x08
#define PCI_OFFSET_HEADER_TYPE     0x0E
#define PCI_OFFSET_BAR0            0x10
#define PCI_OFFSET_CAPABILITIES    0x34
#define PCI_OFFSET_INTERRUPT       0x3C

static pci_device_t pci_devices[PCI_MAXIMUM_DEVICES];
static int pci_devices_found = 0;

static uint32_t pci_address(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    return PCI_ENABLE_BIT | ((uint32_t)bus << 16) | ((uint32_t)device << 11) | ((uint32_t)function << 8) | (offset & 0xFC);
}

static uint32_t pci_raw_read32(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(bus, device, function, offset));
    return port_read32(PCI_CONFIGURATION_DATA_PORT);
}

uint32_t pci_configuration_read32(const pci_device_t *device, uint8_t offset) {
    return pci_raw_read32(device->bus, device->device, device->function, offset);
}

uint16_t pci_configuration_read16(const pci_device_t *device, uint8_t offset) {
    return (uint16_t)(pci_configuration_read32(device, offset) >> ((offset & 2) * 8));
}

uint8_t pci_configuration_read8(const pci_device_t *device, uint8_t offset) {
    return (uint8_t)(pci_configuration_read32(device, offset) >> ((offset & 3) * 8));
}

void pci_configuration_write32(const pci_device_t *device, uint8_t offset, uint32_t value) {
    port_write32(PCI_CONFIGURATION_ADDRESS_PORT, pci_address(device->bus, device->device, device->function, offset));
    port_write32(PCI_CONFIGURATION_DATA_PORT, value);
}

void pci_configuration_write16(const pci_device_t *device, uint8_t offset, uint16_t value) {
    uint32_t shift = (offset & 2) * 8;
    uint32_t dword = pci_configuration_read32(device, offset);
    dword = (dword & ~(0xFFFFu << shift)) | ((uint32_t)value << shift);
    pci_configuration_write32(device, offset, dword);
}

static void pci_record_function(uint8_t bus, uint8_t slot, uint8_t function) {
    if (pci_devices_found >= PCI_MAXIMUM_DEVICES) return;
    pci_device_t *device = &pci_devices[pci_devices_found++];
    uint32_t identifiers = pci_raw_read32(bus, slot, function, PCI_OFFSET_VENDOR_DEVICE);
    uint32_t class_revision = pci_raw_read32(bus, slot, function, PCI_OFFSET_CLASS_REVISION);
    uint32_t interrupt = pci_raw_read32(bus, slot, function, PCI_OFFSET_INTERRUPT);
    device->bus = bus;
    device->device = slot;
    device->function = function;
    device->vendor_id = (uint16_t)identifiers;
    device->device_id = (uint16_t)(identifiers >> 16);
    device->revision = (uint8_t)class_revision;
    device->programming_interface = (uint8_t)(class_revision >> 8);
    device->subclass = (uint8_t)(class_revision >> 16);
    device->class_code = (uint8_t)(class_revision >> 24);
    device->interrupt_line = (uint8_t)interrupt;
    device->interrupt_pin = (uint8_t)(interrupt >> 8);
}

void pci_initialize(void) {
    pci_devices_found = 0;
    for (uint32_t bus = 0; bus < PCI_BUS_COUNT; bus++) {
        for (uint8_t slot = 0; slot < PCI_SLOTS_PER_BUS; slot++) {
            if ((uint16_t)pci_raw_read32((uint8_t)bus, slot, 0, PCI_OFFSET_VENDOR_DEVICE) == PCI_VENDOR_NONE) continue;
            uint8_t header_type = (uint8_t)(pci_raw_read32((uint8_t)bus, slot, 0, PCI_OFFSET_HEADER_TYPE & 0xFC) >> 16);
            uint8_t function_count = (header_type & PCI_HEADER_MULTIFUNCTION) ? PCI_FUNCTIONS_PER_SLOT : 1;
            for (uint8_t function = 0; function < function_count; function++) {
                if ((uint16_t)pci_raw_read32((uint8_t)bus, slot, function, PCI_OFFSET_VENDOR_DEVICE) == PCI_VENDOR_NONE) continue;
                pci_record_function((uint8_t)bus, slot, function);
            }
        }
    }
    serial_puts("[PCI] Enumerated ");
    serial_put_decimal((uint64_t)pci_devices_found);
    serial_puts(" functions.\n");
}

int pci_device_count(void) { return pci_devices_found; }

const pci_device_t *pci_device_at(int index) {
    return (index >= 0 && index < pci_devices_found) ? &pci_devices[index] : NULL;
}

static int pci_index_after(const pci_device_t *previous) {
    return previous ? (int)(previous - pci_devices) + 1 : 0;
}

const pci_device_t *pci_find_next_by_class(uint8_t class_code, uint8_t subclass, const pci_device_t *previous) {
    for (int index = pci_index_after(previous); index < pci_devices_found; index++)
        if (pci_devices[index].class_code == class_code && pci_devices[index].subclass == subclass) return &pci_devices[index];
    return NULL;
}

const pci_device_t *pci_find_next_by_ids(uint16_t vendor_id, uint16_t device_id, const pci_device_t *previous) {
    for (int index = pci_index_after(previous); index < pci_devices_found; index++)
        if (pci_devices[index].vendor_id == vendor_id && pci_devices[index].device_id == device_id) return &pci_devices[index];
    return NULL;
}

void pci_enable(const pci_device_t *device, uint16_t command_bits) {
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND);
    pci_configuration_write16(device, PCI_OFFSET_COMMAND, (uint16_t)(command | command_bits));
}

/* Size probe writes all ones to the BAR; done once per driver init, before the device is enabled. */
int pci_read_bar(const pci_device_t *device, int bar_index, pci_bar_t *bar) {
    if (bar_index < 0 || bar_index > 5) return 0;
    uint8_t offset = (uint8_t)(PCI_OFFSET_BAR0 + bar_index * 4);
    uint32_t low = pci_configuration_read32(device, offset);
    pci_configuration_write32(device, offset, 0xFFFFFFFFu);
    uint32_t size_mask_low = pci_configuration_read32(device, offset);
    pci_configuration_write32(device, offset, low);
    bar->is_io_space = (int)(low & 1);
    bar->is_64_bit = 0;
    if (bar->is_io_space) {
        bar->address = low & ~0x3u;
        bar->size = (uint16_t)(~(size_mask_low & ~0x3u) + 1);
        return bar->address != 0;
    }
    uint64_t address = low & ~0xFu;
    uint64_t size_mask = 0xFFFFFFFF00000000ull | (size_mask_low & ~0xFu);
    if (((low >> 1) & 3) == 2 && bar_index < 5) {
        uint8_t high_offset = (uint8_t)(offset + 4);
        uint32_t high = pci_configuration_read32(device, high_offset);
        pci_configuration_write32(device, high_offset, 0xFFFFFFFFu);
        uint32_t size_mask_high = pci_configuration_read32(device, high_offset);
        pci_configuration_write32(device, high_offset, high);
        address |= (uint64_t)high << 32;
        size_mask = ((uint64_t)size_mask_high << 32) | (size_mask_low & ~0xFu);
        bar->is_64_bit = 1;
    }
    bar->address = address;
    bar->size = ~size_mask + 1;
    return address != 0;
}

uint8_t pci_find_capability(const pci_device_t *device, uint8_t capability_id, uint8_t start_offset) {
    if (!(pci_configuration_read16(device, PCI_OFFSET_STATUS) & PCI_STATUS_CAPABILITY_LIST)) return 0;
    uint8_t offset = start_offset ? (uint8_t)(pci_configuration_read8(device, (uint8_t)(start_offset + 1)) & 0xFC)
                                  : (uint8_t)(pci_configuration_read8(device, PCI_OFFSET_CAPABILITIES) & 0xFC);
    while (offset >= 0x40) {
        if (pci_configuration_read8(device, offset) == capability_id) return offset;
        offset = (uint8_t)(pci_configuration_read8(device, (uint8_t)(offset + 1)) & 0xFC);
    }
    return 0;
}
