/* kernel/linux_compatibility/kernel_bridge.c — maps the Linux shim onto OcarinaOs PMM/VMM, scheduler, PCI and VFS. */
#include "kernel_bridge.h"
#include "bus/pci.h"
#include "cpu/port_io.h"
#include "platform/system_timer.h"
#include "platform/serial.h"
#include "../mm/pmm.h"
#include "../mm/heap.h"
#include "../mm/vmm.h"
#include "../lib/random.h"
#include "../sched/sched.h"
#include "../sched/process.h"
#include "../vfs/vfs.h"
#include "../net/core/network_interface.h"

#define PAGE_BYTES            4096ULL
#define DIAGNOSTIC_PORT       0x80   /* a write stalls the bus for about one microsecond */
#define PCI_OFFSET_COMMAND_REGISTER   0x04
#define PCI_COMMAND_INTX_DISABLE      0x0400
#define LINUX_INTERRUPT_SLOTS         64   /* PCI_MAXIMUM_DEVICES in hal/bus/pci.c */

void *linux_compatibility_heap_allocate(unsigned long size) {
    return heap_allocate(size, MEMORY_TAG_LINUX_COMPATIBILITY);
}

void linux_compatibility_heap_free(void *address) {
    kfree(address);
}

void *linux_compatibility_block_allocate(unsigned long page_count) {
    void *physical = pmm_allocate_block(page_count, MEMORY_TAG_LINUX_COMPATIBILITY);
    return physical ? phys_to_virt((uint64_t)physical) : (void *)0;
}

unsigned long linux_compatibility_block_pages(const void *address) {
    return pmm_block_pages(virt_to_phys((void *)address));
}

void linux_compatibility_block_free(void *address) {
    pmm_free_block(virt_to_phys(address));
}

void *linux_compatibility_pages_allocate(unsigned long page_count) {
    void *physical = pmm_allocate_contiguous(page_count, MEMORY_TAG_LINUX_COMPATIBILITY);
    return physical ? phys_to_virt((uint64_t)physical) : (void *)0;
}

void linux_compatibility_pages_free(void *address, unsigned long page_count) {
    pmm_free_contiguous((void *)virt_to_phys(address), page_count);
}

unsigned long linux_compatibility_direct_map_offset(void) {
    return (unsigned long)phys_to_virt(0);
}

unsigned long linux_compatibility_kernel_physical_base(void) {
    uint64_t *entry = vmm_get_pte(kernel_pagemap, KERNEL_BASE, 0);
    return entry ? (*entry & VMM_ADDRESS_MASK) : 0;
}

void *linux_compatibility_map_mmio(unsigned long physical_address, unsigned long size) {
    return (void *)vmm_map_mmio(physical_address, size);
}

void linux_compatibility_serial_write(const char *text) {
    serial_puts(text);
}

void linux_compatibility_delay_microseconds(unsigned long microseconds) {
    while (microseconds--) port_write8(DIAGNOSTIC_PORT, 0);
}

unsigned long linux_compatibility_monotonic_nanoseconds(void) {
    return system_timer_nanoseconds();
}

void linux_compatibility_random_bytes(void *buffer, unsigned long length) {
    random_bytes(buffer, length);
}

/* A hardware RNG (virtio-rng) is a full-entropy source, like Linux's hwrng quality 1000. */
void linux_compatibility_random_add_hardware(const void *data, unsigned long length) {
    random_add_entropy(data, length, (uint64_t)length * 8);
}

long linux_compatibility_realtime_offset_nanoseconds(void) {
    return system_timer_realtime_offset();
}

/* Implemented by the shim (scheduling.c); weak, because the default kernel links the bridge without the shim. */
#pragma weak linux_compatibility_task_main
void linux_compatibility_task_main(void *task);

static process_t *driver_process;      // one kernel process holds every shim thread
static thread_t  *exited_threads;      // finished shim threads waiting to be freed, linked through wait_next

/* Frees the shim threads that have left the CPU for good; called whenever a shim thread starts or exits. */
static void driver_threads_reap(void) {
    for (thread_t **link = &exited_threads; *link;) {
        thread_t *thread = *link;
        if (!sched_thread_finished(thread)) { link = &thread->wait_next; continue; }
        *link = thread->wait_next;
        thread_destroy(thread);
    }
}

static void driver_thread_trampoline(void) {
    thread_t *self = sched_current();
    linux_compatibility_task_main(self->linux_compatibility_task);
    driver_threads_reap();
    self->wait_next = exited_threads;
    exited_threads = self;
    thread_exit();
}

/* The thread runs linux_compatibility_task_main(task); there is no limit on the number of threads. */
void *linux_compatibility_thread_start(void *task) {
    driver_threads_reap();
    if (!driver_process) driver_process = process_create(PERSONALITY_KERNEL);
    thread_t *thread = driver_process ? thread_create(driver_process, driver_thread_trampoline) : (thread_t *)0;
    if (!thread) return (void *)0;
    thread->linux_compatibility_task = task;
    sched_add_thread(thread);
    return thread;
}

void *linux_compatibility_thread_current(void) { return sched_current(); }

void *linux_compatibility_thread_task(void) { return sched_current()->linux_compatibility_task; }

void linux_compatibility_thread_set_task(void *task) { sched_current()->linux_compatibility_task = task; }

/* Callers re-check their condition: the scheduler may return early, and a wake before the block is kept (docs/scheduler.md). */
void linux_compatibility_thread_block(unsigned long wake_tick) {
    sched_block_current(wake_tick ? wake_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK : 0);
}

void linux_compatibility_thread_wake(void *thread) {
    sched_wake(thread);
}

void linux_compatibility_thread_yield(void) {
    sched_yield();
}

int linux_compatibility_pci_device_count(void) {
    return pci_device_count();
}

void linux_compatibility_pci_location(int index, linux_compatibility_pci_location_t *location) {
    const pci_device_t *device = pci_device_at(index);
    location->bus      = device->bus;
    location->device   = device->device;
    location->function = device->function;
}

uint32_t linux_compatibility_pci_read32(int index, uint8_t offset) {
    return pci_configuration_read32(pci_device_at(index), offset);
}

uint16_t linux_compatibility_pci_read16(int index, uint8_t offset) {
    return pci_configuration_read16(pci_device_at(index), offset);
}

uint8_t linux_compatibility_pci_read8(int index, uint8_t offset) {
    return pci_configuration_read8(pci_device_at(index), offset);
}

void linux_compatibility_pci_write32(int index, uint8_t offset, uint32_t value) {
    pci_configuration_write32(pci_device_at(index), offset, value);
}

void linux_compatibility_pci_write16(int index, uint8_t offset, uint16_t value) {
    pci_configuration_write16(pci_device_at(index), offset, value);
}

typedef struct {
    void                (*signal)(void *context);
    void                 *context;
    pci_interrupt_mode_t  mode;
} linux_interrupt_t;

static linux_interrupt_t linux_interrupts[LINUX_INTERRUPT_SLOTS];

static void linux_interrupt_set_intx_disable(int index, int disabled) {
    const pci_device_t *device = pci_device_at(index);
    uint16_t command = pci_configuration_read16(device, PCI_OFFSET_COMMAND_REGISTER);
    command = disabled ? (uint16_t)(command | PCI_COMMAND_INTX_DISABLE) : (uint16_t)(command & ~PCI_COMMAND_INTX_DISABLE);
    pci_configuration_write16(device, PCI_OFFSET_COMMAND_REGISTER, command);
}

/* The Linux handler needs the kernel lock, so it runs later on the shim's event thread; a level-triggered INTx is quieted meanwhile. */
static void linux_interrupt_dispatch(void *slot) {
    linux_interrupt_t *interrupt = slot;
    int index = (int)(interrupt - linux_interrupts);
    if (interrupt->mode == PCI_INTERRUPT_LEGACY) linux_interrupt_set_intx_disable(index, 1);
    interrupt->signal(interrupt->context);
}

/* Linux drivers here see INTx only (CONFIG_PCI_MSI=n), so MSI-X, which needs driver programming, is never chosen. */
int linux_compatibility_pci_interrupt_attach(int index, void (*signal)(void *context), void *context) {
    if (index < 0 || index >= LINUX_INTERRUPT_SLOTS) return 0;
    linux_interrupt_t *interrupt = &linux_interrupts[index];
    interrupt->signal = signal;
    interrupt->context = context;
    interrupt->mode = pci_attach_interrupt_without_msix(pci_device_at(index), linux_interrupt_dispatch, interrupt);
    return interrupt->mode != PCI_INTERRUPT_NONE;
}

void linux_compatibility_pci_interrupt_detach(int index) {
    linux_interrupt_t *interrupt = &linux_interrupts[index];
    pci_detach_interrupt(pci_device_at(index), linux_interrupt_dispatch, interrupt);
    interrupt->mode = PCI_INTERRUPT_NONE;
}

void linux_compatibility_pci_interrupt_unmask(int index) {
    if (linux_interrupts[index].mode == PCI_INTERRUPT_LEGACY) linux_interrupt_set_intx_disable(index, 0);
}

int linux_compatibility_pci_bar(int index, int bar_index, linux_compatibility_pci_bar_t *bar) {
    pci_bar_t decoded;
    if (!pci_read_bar(pci_device_at(index), bar_index, &decoded)) return 0;
    bar->address     = decoded.address;
    bar->size        = decoded.size;
    bar->is_io_space = decoded.is_io_space;
    bar->is_64_bit   = decoded.is_64_bit;
    return 1;
}

long linux_compatibility_file_size(const char *path) {
    vnode_t *file;
    if (vfs_open(path, VFS_O_RDONLY, &file) != 0) return -1;
    int64_t size = file->size;
    vfs_close(file);
    return size;
}

int linux_compatibility_file_read(const char *path, void *buffer, unsigned long size) {
    vnode_t *file;
    if (vfs_open(path, VFS_O_RDONLY, &file) != 0) return 0;
    int64_t bytes_read = vfs_read(file, buffer, 0, size);
    vfs_close(file);
    return bytes_read == (int64_t)size;
}

/* Weak: the default kernel links the bridge without the shim, and then never registers a Linux netdev. */
#pragma weak linux_compatibility_network_transmit
#pragma weak linux_compatibility_network_link_up

static int linux_network_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    return interface->driver_context ? linux_compatibility_network_transmit(interface->driver_context, frame, length) : -1;
}

/* Linux netdevs hand frames over as they arrive, so there is nothing to poll. */
static int linux_network_poll(network_interface_t *interface, int budget) {
    (void)interface;
    (void)budget;
    return 0;
}

static void linux_network_read_link(network_interface_t *interface, network_link_t *link) {
    link->up = interface->driver_context && linux_compatibility_network_link_up(interface->driver_context);
    link->full_duplex = 0;
    link->speed_megabits_per_second = 0;
}

static const network_driver_operations_t linux_network_operations = {
    .send      = linux_network_send,
    .poll      = linux_network_poll,
    .read_link = linux_network_read_link,
};

void *linux_compatibility_network_register(const unsigned char *mac_address, void *netdev) {
    network_interface_t *interface = network_interface_register("linux", mac_address, &linux_network_operations, netdev);
    if (interface) interface->interrupt_driven = 1;   // frames and link changes are pushed, never polled
    return interface;
}

void linux_compatibility_network_link_changed(void) { network_request_service(); }

/* kernel/net has no interface removal; the interface stays registered but loses its netdev and its link. */
void linux_compatibility_network_unregister(void *interface) {
    network_interface_t *network_interface = interface;
    network_interface->driver_context = (void *)0;
    linux_compatibility_network_link_changed();
}

void linux_compatibility_network_receive(void *interface, const void *frame, unsigned int length) {
    // A Linux driver may hand over a frame while the stack is still transmitting (mac80211_hwsim does): defer it.
    network_interface_receive_deferred(interface, frame, length);
}
