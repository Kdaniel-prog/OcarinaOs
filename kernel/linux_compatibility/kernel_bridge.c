/* kernel/linux_compatibility/kernel_bridge.c — maps the Linux shim onto OcarinaOs PMM/VMM, scheduler, PCI and VFS. */
#include "kernel_bridge.h"
#include "bus/pci.h"
#include "cpu/port_io.h"
#include "cpu/spinlock.h"
#include "platform/serial.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include "../sched/sched.h"
#include "../sched/process.h"
#include "../vfs/vfs.h"

#define PAGE_BYTES            4096ULL
#define DRIVER_THREAD_LIMIT   16
#define DIAGNOSTIC_PORT       0x80   /* a write stalls the bus for about one microsecond */

typedef struct {
    thread_t     *thread;
    void        (*entry)(void *argument);
    void         *argument;
    volatile int  wake_pending;
    volatile int  sleeping;
} driver_thread_t;

static driver_thread_t driver_threads[DRIVER_THREAD_LIMIT];
static uint32_t        world_owned;
static wait_queue_t    world_waiters = WAIT_QUEUE_INITIALIZER;

void *linux_compatibility_pages_allocate(unsigned long page_count) {
    void *physical = pmm_alloc_contiguous(page_count);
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

/* Taken inside wait_queue_wait's condition, which runs under the scheduler lock. */
static int world_try_take(void *context) {
    (void)context;
    return !__atomic_exchange_n(&world_owned, 1, __ATOMIC_ACQUIRE);
}

void linux_compatibility_world_acquire(void) {
    wait_queue_wait(&world_waiters, world_try_take, (void *)0);
}

void linux_compatibility_world_release(void) {
    __atomic_store_n(&world_owned, 0, __ATOMIC_RELEASE);
    wait_queue_wake_all(&world_waiters);
}

static driver_thread_t *driver_thread_find(const thread_t *thread) {
    for (int slot = 0; slot < DRIVER_THREAD_LIMIT; slot++)
        if (driver_threads[slot].thread == thread) return &driver_threads[slot];
    return (driver_thread_t *)0;
}

static void driver_thread_trampoline(void) {
    driver_thread_t *self = driver_thread_find(sched_current());
    linux_compatibility_world_acquire();
    self->entry(self->argument);
    linux_compatibility_world_release();
    self->thread = (thread_t *)0;
    thread_exit();
}

void *linux_compatibility_thread_start(void (*entry)(void *argument), void *argument) {
    driver_thread_t *slot = driver_thread_find((thread_t *)0);
    if (!slot) return (void *)0;
    process_t *process = process_create(PERSONALITY_KERNEL);
    if (!process) return (void *)0;
    thread_t *thread = thread_create(process, driver_thread_trampoline);
    if (!thread) return (void *)0;
    slot->thread       = thread;
    slot->entry        = entry;
    slot->argument     = argument;
    slot->wake_pending = 0;
    slot->sleeping     = 0;
    sched_add_thread(thread);
    return thread;
}

void *linux_compatibility_thread_argument(void) {
    driver_thread_t *self = driver_thread_find(sched_current());
    return self ? self->argument : (void *)0;
}

/* Interrupts stay off from the wake check to the switch; driver threads run on the boot CPU only. */
void linux_compatibility_thread_block(unsigned long wake_tick) {
    driver_thread_t *self = driver_thread_find(sched_current());
    uint64_t flags = interrupts_save_and_disable();
    linux_compatibility_world_release();
    if (!self->wake_pending) {
        self->sleeping = 1;
        sched_block_current(wake_tick);
        self->sleeping = 0;
    }
    self->wake_pending = 0;
    interrupts_restore(flags);
    linux_compatibility_world_acquire();
}

void linux_compatibility_thread_wake(void *thread) {
    uint64_t flags = interrupts_save_and_disable();
    driver_thread_t *sleeper = driver_thread_find(thread);
    if (sleeper) {
        sleeper->wake_pending = 1;
        if (sleeper->sleeping) sched_wake(sleeper->thread);
    }
    interrupts_restore(flags);
}

void linux_compatibility_thread_yield(void) {
    linux_compatibility_world_release();
    sched_yield();
    linux_compatibility_world_acquire();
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
