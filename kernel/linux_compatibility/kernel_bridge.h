/* kernel/linux_compatibility/kernel_bridge.h — the only door from the Linux shim into OcarinaOs kernel services (see docs/drivers/linux-driver-compatibility.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint8_t bus;
    uint8_t device;
    uint8_t function;
} linux_compatibility_pci_location_t;

typedef struct {
    uint64_t address;
    uint64_t size;
    int      is_io_space;
    int      is_64_bit;
} linux_compatibility_pci_bar_t;

void    *linux_compatibility_pages_allocate(uint64_t page_count);
void     linux_compatibility_pages_free(void *address, uint64_t page_count);
uint64_t linux_compatibility_virtual_to_physical(const void *address);
void    *linux_compatibility_physical_to_virtual(uint64_t physical_address);
void    *linux_compatibility_map_mmio(uint64_t physical_address, uint64_t size);

void     linux_compatibility_serial_write(const char *text);
uint64_t linux_compatibility_ticks(void);
void     linux_compatibility_delay_microseconds(uint64_t microseconds);

void    *linux_compatibility_thread_start(void (*entry)(void *argument), void *argument);
void    *linux_compatibility_thread_argument(void);
void     linux_compatibility_thread_block(void);
void     linux_compatibility_thread_wake(void *thread);
void     linux_compatibility_thread_yield(void);

int      linux_compatibility_pci_device_count(void);
void     linux_compatibility_pci_location(int index, linux_compatibility_pci_location_t *location);
uint32_t linux_compatibility_pci_read32(int index, uint8_t offset);
uint16_t linux_compatibility_pci_read16(int index, uint8_t offset);
uint8_t  linux_compatibility_pci_read8(int index, uint8_t offset);
void     linux_compatibility_pci_write32(int index, uint8_t offset, uint32_t value);
void     linux_compatibility_pci_write16(int index, uint8_t offset, uint16_t value);
int      linux_compatibility_pci_bar(int index, int bar_index, linux_compatibility_pci_bar_t *bar);

int64_t  linux_compatibility_file_size(const char *path);
int      linux_compatibility_file_read(const char *path, void *buffer, uint64_t size);
