/* hal/bus/pci.h — shared PCI bus driver: enumeration, configuration space, BARs, capabilities (see docs/hardware.md). */
#pragma once
#include <stdint.h>

#define PCI_COMMAND_IO_SPACE      0x0001
#define PCI_COMMAND_MEMORY_SPACE  0x0002
#define PCI_COMMAND_BUS_MASTER    0x0004

#define PCI_CAPABILITY_MSI        0x05
#define PCI_CAPABILITY_VENDOR     0x09
#define PCI_CAPABILITY_MSIX       0x11

typedef struct {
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

uint32_t pci_configuration_read32(const pci_device_t *device, uint8_t offset);
uint16_t pci_configuration_read16(const pci_device_t *device, uint8_t offset);
uint8_t  pci_configuration_read8(const pci_device_t *device, uint8_t offset);
void     pci_configuration_write32(const pci_device_t *device, uint8_t offset, uint32_t value);
void     pci_configuration_write16(const pci_device_t *device, uint8_t offset, uint16_t value);

void pci_enable(const pci_device_t *device, uint16_t command_bits);
int  pci_read_bar(const pci_device_t *device, int bar_index, pci_bar_t *bar);
uint8_t pci_find_capability(const pci_device_t *device, uint8_t capability_id, uint8_t start_offset);
