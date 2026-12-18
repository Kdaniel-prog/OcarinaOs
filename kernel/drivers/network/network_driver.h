/* kernel/drivers/network/network_driver.h — helpers shared by the Ethernet drivers, and the driver probe list (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include "hal/bus/pci.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/cpu/poll.h"
#include "mm/physical/dma.h"

#define NETWORK_BUFFER_SIZE  2048
#define PCI_VENDOR_INTEL     0x8086
#define PCI_VENDOR_REALTEK   0x10EC

static inline uint32_t mmio_read32(volatile uint8_t *base, uint32_t offset) { return *(volatile uint32_t *)(base + offset); }
static inline uint16_t mmio_read16(volatile uint8_t *base, uint32_t offset) { return *(volatile uint16_t *)(base + offset); }
static inline uint8_t  mmio_read8(volatile uint8_t *base, uint32_t offset)  { return *(volatile uint8_t *)(base + offset); }
static inline void mmio_write32(volatile uint8_t *base, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(base + offset) = value; }
static inline void mmio_write16(volatile uint8_t *base, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(base + offset) = value; }
static inline void mmio_write8(volatile uint8_t *base, uint32_t offset, uint8_t value)   { *(volatile uint8_t *)(base + offset) = value; }

/* Registers every Ethernet driver with the driver model, which binds them to their devices. */
void network_drivers_probe_all(void);

volatile uint8_t *network_map_registers(const pci_device_t *device);
int  network_dma_allocate(uint64_t size, uint64_t address_limit, dma_buffer_t *buffer);
void network_dma_free(dma_buffer_t *buffer, uint64_t size);
/* For waits of milliseconds and more: sleeps instead of polling the register. */
static inline void network_sleep_milliseconds(uint32_t milliseconds) { sched_sleep_until(tick_count + SLEEP_TICKS_FROM_MILLISECONDS(milliseconds)); }
int  network_wait_for_bits(volatile uint8_t *registers, uint32_t offset, uint32_t mask, uint32_t expected, uint32_t timeout_microseconds);
uint16_t network_copy_frame(uint8_t *destination, const uint8_t *frame, uint16_t length);
/* A MAC address as the little-endian register pair every supported NIC uses: bytes 0-3 and bytes 4-5. */
typedef struct { uint32_t low, high; } network_mac_registers_t;
network_mac_registers_t network_mac_registers(const uint8_t mac_address[6]);
void network_driver_report_failure(const char *driver_name, const char *reason);

void virtio_net_driver_register(void);
void e1000_driver_register(void);
void e1000e_driver_register(void);
void igc_driver_register(void);
void rtl8139_driver_register(void);
void r8169_driver_register(void);
void wifi_detect_adapters(void);
