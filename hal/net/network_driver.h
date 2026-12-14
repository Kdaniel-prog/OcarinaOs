/* hal/net/network_driver.h — helpers shared by the Ethernet drivers, and the driver probe list (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include "bus/pci.h"
#include "cpu/poll.h"
#include "mm/dma.h"

#define NETWORK_BUFFER_SIZE  2048
#define PCI_VENDOR_INTEL     0x8086
#define PCI_VENDOR_REALTEK   0x10EC

typedef enum { NETWORK_DMA_ANY_ADDRESS, NETWORK_DMA_BELOW_4_GIGABYTES } network_dma_limit_t;

static inline uint32_t mmio_read32(volatile uint8_t *base, uint32_t offset) { return *(volatile uint32_t *)(base + offset); }
static inline uint16_t mmio_read16(volatile uint8_t *base, uint32_t offset) { return *(volatile uint16_t *)(base + offset); }
static inline uint8_t  mmio_read8(volatile uint8_t *base, uint32_t offset)  { return *(volatile uint8_t *)(base + offset); }
static inline void mmio_write32(volatile uint8_t *base, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(base + offset) = value; }
static inline void mmio_write16(volatile uint8_t *base, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(base + offset) = value; }
static inline void mmio_write8(volatile uint8_t *base, uint32_t offset, uint8_t value)   { *(volatile uint8_t *)(base + offset) = value; }

typedef void (*network_attach_function_t)(const pci_device_t *device);

void network_drivers_probe_all(void);
void network_probe_devices(uint16_t vendor_id, const uint16_t *device_ids, int device_id_count, network_attach_function_t attach);

volatile uint8_t *network_map_registers(const pci_device_t *device);
int  network_dma_allocate(uint64_t size, network_dma_limit_t limit, dma_buffer_t *buffer);
void network_dma_free(dma_buffer_t *buffer, uint64_t size);
int  network_wait_for_bits(volatile uint8_t *registers, uint32_t offset, uint32_t mask, uint32_t expected, uint32_t timeout_microseconds);
uint16_t network_copy_frame(uint8_t *destination, const uint8_t *frame, uint16_t length);
/* A MAC address as the little-endian register pair every supported NIC uses: bytes 0-3 and bytes 4-5. */
typedef struct { uint32_t low, high; } network_mac_registers_t;
network_mac_registers_t network_mac_registers(const uint8_t mac_address[6]);
void network_driver_report_failure(const char *driver_name, const char *reason);

void virtio_net_probe(void);
void e1000_probe(void);
void e1000e_probe(void);
void igc_probe(void);
void rtl8139_probe(void);
void r8169_probe(void);
void wifi_detect_adapters(void);
