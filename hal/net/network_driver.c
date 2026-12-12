/* hal/net/network_driver.c — helpers shared by the Ethernet drivers, and the driver probe list (see docs/drivers/network.md). */
#include "network_driver.h"
#include "network_interface.h"
#include "cpu/port_io.h"
#include "platform/serial.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define PAGE_SIZE                4096
#define POST_CODE_PORT           0x80   /* writes to it take about one microsecond on every PC chipset */
#define FOUR_GIGABYTES           0x100000000ull
#define WAIT_STEP_MICROSECONDS   10

void network_drivers_probe_all(void) {
    virtio_net_probe();
    e1000_probe();
    e1000e_probe();
    igc_probe();
    rtl8139_probe();
    r8169_probe();
    wifi_detect_adapters();
}

void network_probe_devices(uint16_t vendor_id, const uint16_t *device_ids, int device_id_count, network_attach_function_t attach) {
    for (int id_index = 0; id_index < device_id_count; id_index++)
        for (const pci_device_t *device = pci_find_next_by_ids(vendor_id, device_ids[id_index], NULL); device;
             device = pci_find_next_by_ids(vendor_id, device_ids[id_index], device))
            attach(device);
}

volatile uint8_t *network_map_registers(const pci_device_t *device) {
    for (int bar_index = 0; bar_index < 6; bar_index++) {
        pci_bar_t bar;
        int present = pci_read_bar(device, bar_index, &bar);
        if (present && !bar.is_io_space) return (volatile uint8_t *)vmm_map_mmio(bar.address, bar.size);
        if (bar.is_64_bit) bar_index++;
    }
    return NULL;
}

int network_dma_allocate(uint64_t size, network_dma_limit_t limit, network_dma_buffer_t *buffer) {
    uint64_t page_count = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    void *physical = pmm_alloc_contiguous(page_count);
    if (!physical) return 0;
    if (limit == NETWORK_DMA_BELOW_4_GIGABYTES && (uint64_t)physical + page_count * PAGE_SIZE > FOUR_GIGABYTES) {
        pmm_free_contiguous(physical, page_count);
        return 0;
    }
    buffer->physical_address = (uint64_t)physical;
    buffer->virtual_address = (uint8_t *)phys_to_virt(buffer->physical_address);
    for (uint64_t offset = 0; offset < page_count * PAGE_SIZE; offset++) buffer->virtual_address[offset] = 0;
    return 1;
}

void network_delay_microseconds(uint32_t microseconds) {
    while (microseconds--) port_write8(POST_CODE_PORT, 0);
}

int network_wait_for_bits(volatile uint8_t *registers, uint32_t offset, uint32_t mask, uint32_t expected, uint32_t timeout_microseconds) {
    for (uint32_t waited = 0; waited <= timeout_microseconds; waited += WAIT_STEP_MICROSECONDS) {
        if ((mmio_read32(registers, offset) & mask) == expected) return 1;
        network_delay_microseconds(WAIT_STEP_MICROSECONDS);
    }
    return 0;
}

/* Copies a frame into a DMA buffer and zero-pads it to the Ethernet minimum, since not every NIC pads by itself. */
uint16_t network_copy_frame(uint8_t *destination, const uint8_t *frame, uint16_t length) {
    uint16_t offset = 0;
    for (; offset < length; offset++) destination[offset] = frame[offset];
    for (; offset < ETHERNET_MINIMUM_FRAME_LENGTH; offset++) destination[offset] = 0;
    return offset;
}

void network_driver_report_failure(const char *driver_name, const char *reason) {
    serial_puts("["); serial_puts(driver_name); serial_puts("] "); serial_puts(reason); serial_puts("\n");
}
