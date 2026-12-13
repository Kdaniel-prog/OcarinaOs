/* kernel/linux_compatibility/kernel_bridge.h — the only door from the Linux shim into OcarinaOs kernel services (see docs/drivers/linux-driver-compatibility.md). */
#pragma once

/* Plain C types only: Linux's <linux/types.h> and the kernel's <stdint.h> disagree on what uint64_t is. */

typedef struct {
    unsigned char bus;
    unsigned char device;
    unsigned char function;
} linux_compatibility_pci_location_t;

typedef struct {
    unsigned long address;
    unsigned long size;
    int           is_io_space;
    int           is_64_bit;
} linux_compatibility_pci_bar_t;

/* Small objects come from the kernel heap, large ones are PMM blocks that remember their length. */
void         *linux_compatibility_heap_allocate(unsigned long size);
void          linux_compatibility_heap_free(void *address);
void         *linux_compatibility_block_allocate(unsigned long page_count);
unsigned long linux_compatibility_block_pages(const void *address);
void          linux_compatibility_block_free(void *address);
void         *linux_compatibility_pages_allocate(unsigned long page_count);
void          linux_compatibility_pages_free(void *address, unsigned long page_count);
/* Zeroed coherent DMA pages whose last byte lies at or below address_limit (the device mask); NULL when none are free. */
void         *linux_compatibility_dma_pages_allocate(unsigned long page_count, unsigned long long address_limit);
unsigned long linux_compatibility_direct_map_offset(void);
unsigned long linux_compatibility_kernel_physical_base(void);
/* Uncached, or write-combining when write_combining != 0; NULL when the window or memory is exhausted. */
void         *linux_compatibility_map_mmio(unsigned long physical_address, unsigned long size, int write_combining);
void          linux_compatibility_unmap_mmio(volatile void *address);

void          linux_compatibility_serial_write(const char *text);
void          linux_compatibility_delay_microseconds(unsigned long microseconds);
unsigned long linux_compatibility_monotonic_nanoseconds(void);
void          linux_compatibility_random_bytes(void *buffer, unsigned long length);
void          linux_compatibility_random_add_hardware(const void *data, unsigned long length);
long          linux_compatibility_realtime_offset_nanoseconds(void);

/* Starts a kernel thread that runs linux_compatibility_task_main(task) (scheduling.c); NULL when out of memory. */
void         *linux_compatibility_thread_start(void *task);
void         *linux_compatibility_thread_current(void);
/* The Linux task the calling thread runs as, NULL for a kernel thread that never entered Linux code. */
void         *linux_compatibility_thread_task(void);
void          linux_compatibility_thread_set_task(void *task);
/* Sleeps until woken or until tick wake_tick (0 = none); the kernel lock is dropped meanwhile, so other Linux code runs. */
void          linux_compatibility_thread_block(unsigned long wake_tick);
void          linux_compatibility_thread_wake(void *thread);
void          linux_compatibility_thread_yield(void);

int           linux_compatibility_pci_device_count(void);
void          linux_compatibility_pci_location(int index, linux_compatibility_pci_location_t *location);
unsigned int  linux_compatibility_pci_read32(int index, unsigned char offset);
unsigned short linux_compatibility_pci_read16(int index, unsigned char offset);
unsigned char linux_compatibility_pci_read8(int index, unsigned char offset);
void          linux_compatibility_pci_write32(int index, unsigned char offset, unsigned int value);
void          linux_compatibility_pci_write16(int index, unsigned char offset, unsigned short value);
int           linux_compatibility_pci_bar(int index, int bar_index, linux_compatibility_pci_bar_t *bar);
/* signal(context) runs in interrupt context; INTx stays masked at the device until the shim calls unmask. */
int           linux_compatibility_pci_interrupt_attach(int index, void (*signal)(void *context), void *context);
void          linux_compatibility_pci_interrupt_detach(int index);
void          linux_compatibility_pci_interrupt_unmask(int index);

long          linux_compatibility_file_size(const char *path);
int           linux_compatibility_file_read(const char *path, void *buffer, unsigned long size);

/* Ethernet-framed Linux netdevs (Wi-Fi stations) become OcarinaOs network interfaces in kernel/net. */
void         *linux_compatibility_network_register(const unsigned char *mac_address, void *netdev);
void          linux_compatibility_network_unregister(void *interface);
/* A netdev's carrier or up state changed: the network thread re-reads the link. */
void          linux_compatibility_network_link_changed(void);
void          linux_compatibility_network_receive(void *interface, const void *frame, unsigned int length);
/* Implemented by the shim (netdevice.c), called by the bridge. */
int           linux_compatibility_network_transmit(void *netdev, const void *frame, unsigned int length);
int           linux_compatibility_network_link_up(void *netdev);
