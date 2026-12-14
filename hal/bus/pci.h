/* hal/bus/pci.h — shared PCI bus driver: enumeration, configuration space, BARs, capabilities, MSI/MSI-X (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>
#include "cpu/idt.h"

#define PCI_COMMAND_IO_SPACE      0x0001
#define PCI_COMMAND_MEMORY_SPACE  0x0002
#define PCI_COMMAND_BUS_MASTER    0x0004

#define PCI_CAPABILITY_MSI        0x05
#define PCI_CAPABILITY_VENDOR     0x09
#define PCI_CAPABILITY_MSIX       0x11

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
} pci_device_t;

typedef struct {
    uint64_t address;      /* physical address (memory BAR) or port number (I/O BAR) */
    uint64_t size;
    int      is_io_space;
    int      is_64_bit;
} pci_bar_t;

void pci_initialize(void);
int  pci_device_count(void);
const pci_device_t *pci_device_at(int index);

/* Iterators: pass NULL to get the first match, then the previous result to get the next one. */
const pci_device_t *pci_find_next_by_class(uint8_t class_code, uint8_t subclass, const pci_device_t *previous);
const pci_device_t *pci_find_next_by_ids(uint16_t vendor_id, uint16_t device_id, const pci_device_t *previous);

uint32_t pci_configuration_read32(const pci_device_t *device, uint16_t offset);
uint16_t pci_configuration_read16(const pci_device_t *device, uint16_t offset);
uint8_t  pci_configuration_read8(const pci_device_t *device, uint16_t offset);
void     pci_configuration_write32(const pci_device_t *device, uint16_t offset, uint32_t value);
void     pci_configuration_write16(const pci_device_t *device, uint16_t offset, uint16_t value);
void     pci_configuration_write8(const pci_device_t *device, uint16_t offset, uint8_t value);

void pci_enable(const pci_device_t *device, uint16_t command_bits);
/* kexec: no device may DMA into memory the next kernel is copied over (Linux pci_device_shutdown clears it too). */
void pci_disable_bus_mastering_all(void);
int  pci_read_bar(const pci_device_t *device, int bar_index, pci_bar_t *bar);
uint8_t pci_find_capability(const pci_device_t *device, uint8_t capability_id, uint8_t start_offset);

/* MSI/MSI-X target the bootstrap CPU with a vector from idt_allocate_vector(); both return 0 on success, -1 if unsupported. */
int      pci_enable_msi(const pci_device_t *device, uint8_t vector);
int      pci_enable_msix(const pci_device_t *device, uint16_t entry_index, uint8_t vector);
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
/* Undoes pci_attach_interrupt on a driver's error or removal path. */
void pci_detach_interrupt(const pci_device_t *device, interrupt_handler_t handler, void *context);
