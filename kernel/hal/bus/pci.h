/* kernel/hal/bus/pci.h — shared PCI bus driver: enumeration, configuration space, BARs, capabilities, MSI/MSI-X (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>
#include "hal/cpu/interrupts/idt.h"
#include "device/device.h"

#define PCI_COMMAND_IO_SPACE      0x0001
#define PCI_COMMAND_MEMORY_SPACE  0x0002
#define PCI_COMMAND_BUS_MASTER    0x0004

#define PCI_CAPABILITY_MSI        0x05
#define PCI_CAPABILITY_VENDOR     0x09
#define PCI_CAPABILITY_EXPRESS    0x10
#define PCI_CAPABILITY_MSIX       0x11
#define PCI_EXTENDED_CAPABILITY_RESIZABLE_BAR 0x15

typedef struct pci_device {
    uint8_t  bus;
    uint8_t  device;
    uint8_t  function;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t  class_code;
    uint8_t  subclass;
    uint8_t  programming_interface;
    uint8_t  revision;
    uint8_t  interrupt_line;
    uint8_t  interrupt_pin;
    const struct pci_device *parent_bridge;   /* the PCI-to-PCI bridge in front of this bus, NULL on a root bus */
    device_t *driver_model_device;            /* its device in the driver model (pci_bus.c) */
} pci_device_t;

/* Driver ID table entry (Linux pci_device_id subset): PCI_ANY_ID matches any ID, class_value is masked by class_mask. */
#define PCI_ANY_ID 0xFFFFFFFFu
typedef struct {
    uint32_t  vendor_id;
    uint32_t  device_id;
    uint32_t  class_value;    /* class << 16 | subclass << 8 | programming interface */
    uint32_t  class_mask;
    uintptr_t driver_data;
} pci_device_id_t;

/* A table ends with PCI_TABLE_END. */
#define PCI_DEVICE_ENTRY(vendor, device)          { (vendor), (device), 0, 0, 0 }
#define PCI_DEVICE_ENTRY_DATA(vendor, device, data) { (vendor), (device), 0, 0, (data) }
#define PCI_CLASS_ENTRY(class_code, subclass)     { PCI_ANY_ID, PCI_ANY_ID, (uint32_t)(class_code) << 16 | (uint32_t)(subclass) << 8, 0xFFFF00u, 0 }
#define PCI_CLASS_INTERFACE_ENTRY(class_code, subclass, interface) \
    { PCI_ANY_ID, PCI_ANY_ID, (uint32_t)(class_code) << 16 | (uint32_t)(subclass) << 8 | (interface), 0xFFFFFFu, 0 }
#define PCI_TABLE_END                             { 0, 0, 0, 0, 0 }

extern bus_type_t pci_bus_type;

static inline const pci_device_t *pci_device_of(const device_t *device) { return device->bus_data; }
static inline const pci_device_id_t *pci_match_of(const device_t *device) { return device->match; }

typedef struct {
    uint64_t address;      /* physical address (memory BAR) or port number (I/O BAR) */
    uint64_t size;
    int      is_io_space;
    int      is_64_bit;
    int      is_prefetchable;
} pci_bar_t;

/* Enumerates the functions and adds them to the driver model; needs /sys mounted. */
void pci_initialize(void);
int  pci_device_count(void);
const pci_device_t *pci_device_at(int index);

/* Iterators: pass NULL to get the first match, then the previous result to get the next one. */
const pci_device_t *pci_find_next_by_class(uint8_t class_code, uint8_t subclass, const pci_device_t *previous);

uint32_t pci_configuration_read32(const pci_device_t *device, uint16_t offset);
uint16_t pci_configuration_read16(const pci_device_t *device, uint16_t offset);
uint8_t  pci_configuration_read8(const pci_device_t *device, uint16_t offset);
void     pci_configuration_write32(const pci_device_t *device, uint16_t offset, uint32_t value);
void     pci_configuration_write16(const pci_device_t *device, uint16_t offset, uint16_t value);
void     pci_configuration_write8(const pci_device_t *device, uint16_t offset, uint8_t value);

void pci_enable(const pci_device_t *device, uint16_t command_bits);
/* kexec: no device may DMA into memory the next kernel is copied over (Linux pci_device_shutdown clears it too). */
void pci_disable_bus_mastering(const pci_device_t *device);
void pci_disable_bus_mastering_all(void);
int  pci_read_bar(const pci_device_t *device, int bar_index, pci_bar_t *bar);
/* The BAR's address without the size probe, safe on a device that is decoding; 0 when unassigned. */
uint64_t pci_bar_address(const pci_device_t *device, int bar_index);
uint8_t pci_find_capability(const pci_device_t *device, uint8_t capability_id, uint8_t start_offset);
/* PCIe extended capability (offset 0x100 and up, ECAM only); 0 when absent or the space is not reachable. */
uint16_t pci_find_extended_capability(const pci_device_t *device, uint16_t capability_id);
/* PCIe function level reset; sleeps, so call it from a thread. Restores the header, not MSI/MSI-X: attach interrupts again. 1 = done, 0 = no FLR or no answer. */
int pci_function_reset(const pci_device_t *device);
/* System sleep, interrupts off: keeps the Q35/ICH9 chipset registers (ECAM, ACPI PM base) and writes back the ones the firmware's resume left at reset values. */
void pci_chipset_suspend(void);
void pci_chipset_resume(void);

/* MSI/MSI-X target the bootstrap CPU with a vector from idt_allocate_vector(); both return 0 on success, -1 if unsupported. */
int      pci_enable_msi(const pci_device_t *device, uint8_t vector);
int      pci_enable_msix(const pci_device_t *device, uint16_t entry_index, uint8_t vector);
/* Per-queue interrupts: entry entry_index sends vector to the CPU with this local APIC ID; 0 or -1 as above. */
int      pci_enable_msix_on_cpu(const pci_device_t *device, uint16_t entry_index, uint8_t vector, uint32_t destination_apic_id);
uint16_t pci_msix_table_size(const pci_device_t *device);   /* 0 = no MSI-X capability */
typedef enum {
    PCI_INTERRUPT_NONE,
    PCI_INTERRUPT_LEGACY,   /* shared INTx line: the IOAPIC input from the ACPI _PRT, else the firmware's ISA line */
    PCI_INTERRUPT_MSI,
    PCI_INTERRUPT_MSIX,     /* table entry 0 */
} pci_interrupt_mode_t;

/* Installs handler on MSI-X entry 0, else MSI, else the legacy INTx line, and logs the choice. */
pci_interrupt_mode_t pci_attach_interrupt(const pci_device_t *device, interrupt_handler_t handler, void *context);
/* For devices whose MSI-X mode needs per-cause routing the driver does not program (MSI, else INTx). */
pci_interrupt_mode_t pci_attach_interrupt_without_msix(const pci_device_t *device, interrupt_handler_t handler, void *context);
/* Clears the MSI and MSI-X enable bits; the vectors stay with whoever allocated them. */
void pci_disable_message_interrupts(const pci_device_t *device);
/* Undoes pci_attach_interrupt on a driver's error or removal path. */
void pci_detach_interrupt(const pci_device_t *device, interrupt_handler_t handler, void *context);

/* Between pci.c and pci_bus.c */
void pci_bus_add_devices(void);
volatile uint32_t *pci_msix_table_mapped(const pci_device_t *device);   /* NULL when no driver mapped the MSI-X table */
