/* kernel/driver_compatibility/linux/kernel_bridge.c — maps the Linux shim onto OcarinaOs PMM/VMM, scheduler, PCI and VFS. */
#include "kernel_bridge.h"
#include "hal/bus/pci.h"
#include "hal/platform/time/system_timer.h"
#include "core/panic/panic.h"
#include "core/log/log.h"
#include "hal/platform/serial.h"
#include "mm/physical/pmm.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "mm/physical/dma.h"
#include "lib/crypto/random.h"
#include "lib/memory.h"
#include "hal/cpu/spinlock.h"
#include "sched/sched.h"
#include "sched/process.h"
#include "lib/locks/sleep_lock.h"
#include "vfs/vfs.h"
#include "net/core/network_interface.h"
#include "compatibility/linux/network/netlink/generic_netlink.h"
#include "compatibility/linux/linux_uapi.h"
#include "core/boot_parameters.h"
#include "mm/reclaim/reclaim.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"

#define PAGE_BYTES            4096ULL
#define PCI_OFFSET_COMMAND_REGISTER   0x04
#define PCI_COMMAND_INTX_DISABLE      0x0400
#define LINUX_INTERRUPT_SLOTS         64   /* PCI_MAXIMUM_DEVICES in hal/bus/pci.c */

void *linux_compatibility_heap_allocate(unsigned long size) {
    return heap_allocate(size, MEMORY_TAG_LINUX_COMPATIBILITY);
}

void linux_compatibility_heap_free(void *address) {
    kfree(address);
}

/* Linux's vmemmap: one 64-byte struct page per physical page, mapped one backing page at a time (see docs/kernel/memory.md). */
#define VMEMMAP_BASE            0xFFFFEA0000000000ULL
#define VMEMMAP_STRUCT_BYTES    56ULL   /* sizeof(struct page); page.c checks it at build time */

static spinlock_t vmemmap_lock = SPINLOCK_INITIALIZER;
static unsigned long vmemmap_backing_pages;

unsigned long linux_compatibility_vmemmap_base(void) {
    return VMEMMAP_BASE;
}

void linux_compatibility_vmemmap_reserve(void) {
    vmm_get_pte(kernel_pagemap, VMEMMAP_BASE, 1);
}

static wait_queue_t drivers_ready_queue = WAIT_QUEUE_INITIALIZER;
static uint32_t drivers_ready;

static int drivers_ready_condition(void *context) {
    (void)context;
    return (int)__atomic_load_n(&drivers_ready, __ATOMIC_ACQUIRE);
}

void linux_compatibility_drivers_ready(void) {
    __atomic_store_n(&drivers_ready, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&drivers_ready_queue);
}

void linux_compatibility_wait_for_drivers(void) {
    wait_queue_wait(&drivers_ready_queue, drivers_ready_condition, NULL);
}

unsigned long linux_compatibility_vmemmap_backing_pages(void) {
    return vmemmap_backing_pages;
}

unsigned long linux_compatibility_frame_pages(void) {
    return pmm_tag_pages(MEMORY_TAG_LINUX_PAGES);
}

/* Maps the zeroed vmemmap pages that cover the page_count pages at address; 0, or -1 when memory runs out. */
static int vmemmap_back(const void *address, unsigned long page_count) {
    uint64_t first = virt_to_phys((void *)address) / PAGE_BYTES;
    int result = 0;
    uint64_t flags = spinlock_acquire_save(&vmemmap_lock);
    uint64_t last_backing = ((first + page_count) * VMEMMAP_STRUCT_BYTES - 1) / PAGE_BYTES;
    for (uint64_t backing = first * VMEMMAP_STRUCT_BYTES / PAGE_BYTES; backing <= last_backing; backing++) {
        uint64_t *entry = vmm_get_pte(kernel_pagemap, VMEMMAP_BASE + backing * PAGE_BYTES, 1);
        if (*entry & VMM_PRESENT) continue;
        void *page = pmm_allocate_page(MEMORY_TAG_LINUX_COMPATIBILITY);
        if (!page) { result = -1; break; }
        memset(phys_to_virt((uint64_t)page), 0, PAGE_BYTES);
        *entry = (uint64_t)page | VMM_PRESENT | VMM_WRITABLE | VMM_NX;
        vmemmap_backing_pages++;
    }
    spinlock_release_restore(&vmemmap_lock, flags);
    return result;
}

void *linux_compatibility_block_allocate(unsigned long page_count) {
    void *physical = pmm_allocate_block(page_count, MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!physical) return (void *)0;
    void *address = phys_to_virt((uint64_t)physical);
    if (vmemmap_back(address, page_count)) {
        pmm_free_block((uint64_t)physical);
        return (void *)0;
    }
    return address;
}

unsigned long linux_compatibility_block_pages(const void *address) {
    return pmm_block_pages(virt_to_phys((void *)address));
}

void linux_compatibility_block_free(void *address) {
    pmm_free_block(virt_to_phys(address));
}

void *linux_compatibility_frames_allocate(unsigned long page_count, unsigned long long address_limit) {
    void *physical = pmm_allocate_block_below(page_count, address_limit, MEMORY_TAG_LINUX_PAGES);
    if (!physical) return (void *)0;
    void *address = phys_to_virt((uint64_t)physical);
    if (vmemmap_back(address, page_count)) {
        pmm_free_block((uint64_t)physical);
        return (void *)0;
    }
    return address;
}

unsigned long linux_compatibility_frames_free(void *address) {
    return pmm_page_tag(virt_to_phys(address)) == MEMORY_TAG_LINUX_PAGES ? pmm_free_block(virt_to_phys(address)) : 0;
}

void linux_compatibility_frames_split(void *address) {
    pmm_split_block(virt_to_phys(address));
}

void linux_compatibility_memory_pages(unsigned long *total_pages, unsigned long *free_pages) {
    *total_pages = pmm_total_pages();
    *free_pages = pmm_free_pages();
}

/* Weak: the default kernel links the bridge without the shim, and then never registers it. */
#pragma weak linux_compatibility_shrink

static uint64_t linux_reclaim_shrink(uint64_t target) {
    return linux_compatibility_shrink(target);
}

void linux_compatibility_reclaim_register(void) {
    reclaim_set_cache_shrinker(linux_reclaim_shrink);
}

void linux_compatibility_pages_free(void *address, unsigned long page_count) {
    pmm_free_contiguous((void *)virt_to_phys(address), page_count);
}

void *linux_compatibility_dma_pages_allocate(unsigned long page_count, unsigned long long address_limit) {
    dma_buffer_t buffer;
    if (!dma_allocate_tagged(page_count, address_limit, &buffer, MEMORY_TAG_LINUX_COMPATIBILITY)) return (void *)0;
    if (vmemmap_back(buffer.virtual_address, page_count)) {
        dma_free(buffer.physical_address, page_count);
        return (void *)0;
    }
    return buffer.virtual_address;
}

unsigned long linux_compatibility_direct_map_offset(void) {
    return (unsigned long)phys_to_virt(0);
}

unsigned long linux_compatibility_kernel_physical_base(void) {
    uint64_t *entry = vmm_get_pte(kernel_pagemap, KERNEL_BASE, 0);
    return entry ? (*entry & VMM_ADDRESS_MASK) : 0;
}

void *linux_compatibility_map_frames(const unsigned long *frames, unsigned int count, unsigned long memory_type) {
    for (unsigned int index = 0; index < count; index++) {
        memory_tag_t tag = pmm_page_tag(frames[index]);   // shim pages or coherent DMA pages (TTM's DMA pool maps those too)
        if (tag != MEMORY_TAG_LINUX_PAGES && tag != MEMORY_TAG_LINUX_COMPATIBILITY) return NULL;
    }
    return vmm_map_page_array(frames, count, memory_type);
}

unsigned long linux_compatibility_mapped_frame(const void *address) {
    return vmm_page_array_physical(address);
}

void *linux_compatibility_map_mmio(unsigned long physical_address, unsigned long size, int write_combining) {
    return write_combining ? vmm_map_mmio_write_combining(physical_address, size) : vmm_map_mmio(physical_address, size);
}

void linux_compatibility_unmap_mmio(volatile void *address) {
    vmm_unmap_mmio(address);
}

void linux_compatibility_log_write(unsigned int level, const char *text) {
    log_puts(level, text);
}

void linux_compatibility_panic(const char *reason) {
    kernel_panic("%s", reason);
}

void linux_compatibility_delay_microseconds(unsigned long microseconds) {
    system_timer_delay_microseconds((uint32_t)microseconds);
}

/* Also moves jiffies on: a CPU busy in Linux code takes no tick interrupt, and the event thread compares both clocks. */
unsigned long linux_compatibility_monotonic_nanoseconds(void) {
    uint64_t now = system_timer_nanoseconds();
    system_timer_update_ticks(now);
    return now;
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

/* Linux code runs on one CPU at a time under this lock, not the kernel lock (docs/drivers/linux-driver-compatibility.md, "Threads and the Linux lock"). */
static sleep_lock_t linux_lock = SLEEP_LOCK_INITIALIZER;
static thread_t    *linux_lock_owner;   /* written only by the owner, so a thread reading itself here is exact */

void linux_compatibility_lock_acquire(void) {
    sleep_lock_acquire(&linux_lock);
    __atomic_store_n(&linux_lock_owner, sched_current(), __ATOMIC_RELAXED);
}

int linux_compatibility_lock_try_acquire(void) {
    if (!sleep_lock_try_acquire(&linux_lock)) return 0;
    __atomic_store_n(&linux_lock_owner, sched_current(), __ATOMIC_RELAXED);
    return 1;
}

void linux_compatibility_lock_release(void) {
    __atomic_store_n(&linux_lock_owner, (thread_t *)0, __ATOMIC_RELAXED);
    sleep_lock_release(&linux_lock);
}

int linux_compatibility_lock_held(void) { return __atomic_load_n(&linux_lock_owner, __ATOMIC_RELAXED) == sched_current(); }

#pragma weak linux_compatibility_current_refresh
void *linux_compatibility_current_refresh(void);

/* Bridge calls that may sleep long or take the network lock drop the Linux lock, so other Linux code runs meanwhile. */
static int linux_lock_drop(void) {
    int held = linux_compatibility_lock_held();
    if (held) linux_compatibility_lock_release();
    return held;
}

static void linux_lock_retake(int held) {
    if (!held) return;
    linux_compatibility_lock_acquire();
    linux_compatibility_current_refresh();   // another Linux thread may have run meanwhile
}

static void driver_thread_trampoline(void) {
    linux_compatibility_task_main(sched_current()->linux_compatibility_task);
    thread_exit();   // the kernel services thread frees the thread and its process
}

/* The thread runs linux_compatibility_task_main(task); there is no limit on the number of threads. */
void *linux_compatibility_thread_start(void *task) {
    process_t *process = process_create(PERSONALITY_KERNEL);
    thread_t *thread = process ? thread_create(process, driver_thread_trampoline) : (thread_t *)0;
    if (!thread) {
        if (process) process_release(process);
        return (void *)0;
    }
    thread->linux_compatibility_task = task;
    sched_add_thread(thread);
    return thread;
}

void *linux_compatibility_thread_current(void) { return sched_current(); }

void *linux_compatibility_thread_task(void) { return sched_current()->linux_compatibility_task; }

void linux_compatibility_thread_set_task(void *task) { sched_current()->linux_compatibility_task = task; }

/* Callers re-check their condition: the scheduler may return early, and a wake before the block is kept (docs/kernel/scheduler.md). */
void linux_compatibility_thread_block(unsigned long long wake_time) {
    sched_block_current(wake_time);
}

void linux_compatibility_thread_wake(void *thread) {
    sched_wake(thread);
}

void linux_compatibility_thread_yield(void) {
    sched_yield();
}

void linux_compatibility_thread_set_nice(void *thread, int nice) {
    sched_set_nice(thread, nice);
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

/* The Linux handler needs the Linux lock, so it runs later on its line's irq thread; a level-triggered INTx is quieted meanwhile. */
static void linux_interrupt_dispatch(void *slot) {
    linux_interrupt_t *interrupt = slot;
    int index = (int)(interrupt - linux_interrupts);
    if (interrupt->mode == PCI_INTERRUPT_LEGACY) linux_interrupt_set_intx_disable(index, 1);
    interrupt->signal(interrupt->context);
}

/* A driver that asked for no vectors gets its device interrupt as one MSI when it can, else INTx; MSI-X needs the driver's own vectors. */
static int linux_intx_attach(int index, void (*signal)(void *context), void *context) {
    linux_interrupt_t *interrupt = &linux_interrupts[index];
    interrupt->signal = signal;
    interrupt->context = context;
    interrupt->mode = pci_attach_interrupt_without_msix(pci_device_at(index), linux_interrupt_dispatch, interrupt);
    return interrupt->mode != PCI_INTERRUPT_NONE;
}

/* One MSI or MSI-X vector the driver allocated with pci_alloc_irq_vectors; signal is NULL until request_irq. */
typedef struct {
    void (*signal)(void *context);
    void  *context;
    int    idt_vector;
} linux_message_vector_t;

typedef struct {
    linux_message_vector_t *vectors;
    int                     count;
} linux_message_vectors_t;

static linux_message_vectors_t linux_message_vectors[LINUX_INTERRUPT_SLOTS];

static void linux_message_vector_dispatch(void *slot) {
    linux_message_vector_t *vector = slot;
    void (*signal)(void *context) = __atomic_load_n(&vector->signal, __ATOMIC_ACQUIRE);
    if (signal) signal(vector->context);
}

static linux_message_vector_t *linux_message_vector(const linux_compatibility_interrupt_source_t *source) {
    if (source->device_index < 0 || source->device_index >= LINUX_INTERRUPT_SLOTS || source->vector_number < 0) return NULL;
    linux_message_vectors_t *table = &linux_message_vectors[source->device_index];
    return source->vector_number < table->count ? &table->vectors[source->vector_number] : NULL;
}

int linux_compatibility_pci_interrupt_attach(const linux_compatibility_interrupt_source_t *source,
                                             void (*signal)(void *context), void *context) {
    if (source->vector_number == LINUX_COMPATIBILITY_INTX)
        return source->device_index >= 0 && source->device_index < LINUX_INTERRUPT_SLOTS &&
               linux_intx_attach(source->device_index, signal, context);
    linux_message_vector_t *vector = linux_message_vector(source);
    if (!vector) return 0;
    vector->context = context;
    __atomic_store_n(&vector->signal, signal, __ATOMIC_RELEASE);
    return 1;
}

void linux_compatibility_pci_interrupt_detach(const linux_compatibility_interrupt_source_t *source) {
    if (source->vector_number != LINUX_COMPATIBILITY_INTX) {
        linux_message_vector_t *vector = linux_message_vector(source);
        if (vector) __atomic_store_n(&vector->signal, NULL, __ATOMIC_RELEASE);
        return;
    }
    linux_interrupt_t *interrupt = &linux_interrupts[source->device_index];
    pci_detach_interrupt(pci_device_at(source->device_index), linux_interrupt_dispatch, interrupt);
    interrupt->mode = PCI_INTERRUPT_NONE;
}

/* Message interrupts are edge-triggered, so only INTx is ever masked. */
void linux_compatibility_pci_interrupt_unmask(const linux_compatibility_interrupt_source_t *source) {
    if (source->vector_number == LINUX_COMPATIBILITY_INTX && linux_interrupts[source->device_index].mode == PCI_INTERRUPT_LEGACY)
        linux_interrupt_set_intx_disable(source->device_index, 0);
}

/* As Linux's pci_free_irq_vectors: messages off, INTx back on, the first allocated IDT vectors returned. */
static void linux_message_vectors_release(int index, int allocated) {
    linux_message_vectors_t *table = &linux_message_vectors[index];
    pci_disable_message_interrupts(pci_device_at(index));
    linux_interrupt_set_intx_disable(index, 0);
    for (int number = 0; number < allocated; number++) idt_register_handler((uint8_t)table->vectors[number].idt_vector, NULL, NULL);
    kfree(table->vectors);
    *table = (linux_message_vectors_t){ 0 };
}

int linux_compatibility_pci_message_vectors_enable(int index, int count, int msix) {
    if (index < 0 || index >= LINUX_INTERRUPT_SLOTS || count < 1 || count > LINUX_COMPATIBILITY_MESSAGE_VECTORS_MAXIMUM) return 0;
    linux_message_vectors_t *table = &linux_message_vectors[index];
    if (table->count || (!msix && count != 1)) return 0;
    table->vectors = heap_allocate(sizeof(linux_message_vector_t) * (unsigned long)count, MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!table->vectors) return 0;
    memset(table->vectors, 0, sizeof(linux_message_vector_t) * (unsigned long)count);
    const pci_device_t *device = pci_device_at(index);
    for (int number = 0; number < count; number++) {
        int idt_vector = idt_allocate_vector(linux_message_vector_dispatch, &table->vectors[number]);
        if (idt_vector < 0) {
            linux_message_vectors_release(index, number);
            return 0;
        }
        table->vectors[number].idt_vector = idt_vector;
        if ((msix ? pci_enable_msix(device, (uint16_t)number, (uint8_t)idt_vector) : pci_enable_msi(device, (uint8_t)idt_vector)) != 0) {
            linux_message_vectors_release(index, number + 1);
            return 0;
        }
    }
    table->count = count;
    return 1;
}

void linux_compatibility_pci_message_vectors_disable(int index) {
    if (index >= 0 && index < LINUX_INTERRUPT_SLOTS && linux_message_vectors[index].count)
        linux_message_vectors_release(index, linux_message_vectors[index].count);
}

int linux_compatibility_pci_message_vector_count(int index) {
    return index >= 0 && index < LINUX_INTERRUPT_SLOTS ? linux_message_vectors[index].count : 0;
}

int linux_compatibility_pci_msix_table_size(int index) {
    return pci_msix_table_size(pci_device_at(index));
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

int linux_compatibility_graphics_enabled(void) {
    return boot_parameters.linux_graphics && !boot_parameters.mode_setting_disabled;
}

int linux_compatibility_lid_state(void) { return acpi_lid_state(); }

long linux_compatibility_firmware_size(const char *path) {
    vnode_t *file;
    if (vfs_lookup(path, &file) != 0) return -1;
    int64_t size = file->size;
    vnode_release(file);
    return size;
}

int linux_compatibility_firmware_read(const char *path, void *buffer, unsigned long size) {
    vnode_t *file;
    if (vfs_lookup(path, &file) != 0) return 0;
    int held = linux_lock_drop();   // a disk read may sleep long
    int64_t bytes_read = vfs_read(file, buffer, 0, size);
    linux_lock_retake(held);
    vnode_release(file);
    return bytes_read == (int64_t)size;
}

/* Weak: the default kernel links the bridge without the shim, and then never registers a Linux netdev or family. */
#pragma weak linux_compatibility_network_transmit
#pragma weak linux_compatibility_network_link_up
#pragma weak linux_compatibility_network_open
#pragma weak linux_compatibility_generic_receive
#pragma weak linux_compatibility_generic_dump_next
#pragma weak linux_compatibility_generic_dump_finish
#pragma weak linux_compatibility_netlink_released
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

/* dev_open or dev_close by ifindex: the netdev reports the new state through linux_compatibility_network_set_administrative. */
static int linux_network_set_up(network_interface_t *interface, int up) {
    return interface->driver_context ? linux_compatibility_network_open(interface->index, up) : -ENODEV;
}

static const network_driver_operations_t linux_network_operations = {
    .send      = linux_network_send,
    .poll      = linux_network_poll,
    .read_link = linux_network_read_link,
    .set_up    = linux_network_set_up,
};

void *linux_compatibility_network_register(const unsigned char *mac_address, void *netdev, const char *name) {
    network_interface_description_t description = {
        .driver_name = "linux", .name = name, .mac_address = mac_address,
        .operations = &linux_network_operations, .driver_context = netdev,
    };
    int held = linux_lock_drop();
    network_interface_t *interface = network_interface_add(&description);
    if (interface) {
        interface->interrupt_driven = 1;   // frames and link changes are pushed, never polled
        network_interface_set_administrative_up(interface, 0);   // down until dev_open, as a fresh Linux netdev
    }
    linux_lock_retake(held);
    return interface;
}

int linux_compatibility_network_index(const void *interface) { return ((const network_interface_t *)interface)->index; }

int linux_compatibility_network_index_allocate(void) {
    int held = linux_lock_drop();
    int index = network_interface_allocate_index();
    linux_lock_retake(held);
    return index;
}

void linux_compatibility_network_set_administrative(void *interface, int up) {
    int held = linux_lock_drop();
    network_interface_set_administrative_up(interface, up);
    linux_lock_retake(held);
}

void linux_compatibility_network_link_changed(void) { network_request_service(); }

void linux_compatibility_network_unregister(void *interface) {
    network_interface_t *network_interface = interface;
    network_interface->driver_context = (void *)0;   // the removal below must not call back into the dying netdev
    int held = linux_lock_drop();
    network_interface_unregister(network_interface);
    linux_lock_retake(held);
}

void linux_compatibility_network_receive(void *interface, const void *frame, unsigned int length) {
    // A Linux driver may hand over a frame while the stack is still transmitting (mac80211_hwsim does): defer it.
    network_interface_receive_deferred(interface, frame, length);
}

/* Generic netlink: shim families on the kernel's NETLINK_GENERIC registry. */

_Static_assert(sizeof(linux_compatibility_generic_operation_t) == sizeof(generic_netlink_operation_t),
               "the shim's operation list is handed to the registry as it is");

static int linux_generic_receive(generic_netlink_family_t *family, const struct nlmsghdr *request,
                                 const netlink_sender_t *sender) {
    const linux_compatibility_generic_family_t *description = family->context;
    linux_compatibility_netlink_request_t shim_request = {
        .message = request, .length = request->nlmsg_len, .port_id = sender->port_id, .privileged = sender->privileged,
    };
    return linux_compatibility_generic_receive(description->family, &shim_request);
}

static void linux_generic_socket_released(uint32_t port_id) { linux_compatibility_netlink_released(port_id); }

int linux_compatibility_generic_register(linux_compatibility_generic_family_t *description) {
    generic_netlink_family_t *family = heap_allocate(sizeof(*family), MEMORY_TAG_LINUX_COMPATIBILITY);
    if (!family) return -ENOMEM;
    *family = (generic_netlink_family_t){
        .name = description->name, .version = description->version, .header_size = description->header_size,
        .maximum_attribute = description->maximum_attribute,
        .operations = (const generic_netlink_operation_t *)description->operations,
        .operation_count = description->operation_count, .group_names = description->group_names,
        .group_count = description->group_count, .receive = linux_generic_receive, .context = description,
    };
    int error = generic_netlink_register(family);
    if (error) { kfree(family); return error; }
    generic_netlink_set_release_observer(linux_generic_socket_released);
    description->id = family->id;
    description->first_group = family->first_group;
    description->registration = family;
    return 0;
}

void linux_compatibility_generic_unregister(linux_compatibility_generic_family_t *description) {
    generic_netlink_unregister(description->registration);
    kfree(description->registration);
    description->registration = (void *)0;
}

int linux_compatibility_netlink_unicast(unsigned int port_id, const void *data, unsigned int length) {
    return netlink_socket_unicast(NETLINK_GENERIC, port_id, data, length);
}

int linux_compatibility_netlink_broadcast(unsigned int group, unsigned int excluded_port, const void *data,
                                          unsigned int length) {
    netlink_multicast_t multicast = { group, excluded_port };
    return netlink_socket_broadcast(NETLINK_GENERIC, &multicast, data, length);
}

static const netlink_dump_operations_t linux_generic_dump_operations = {
    .next   = linux_compatibility_generic_dump_next,
    .finish = linux_compatibility_generic_dump_finish,
};

int linux_compatibility_netlink_dump_start(unsigned int port_id, void *dump) {
    return netlink_socket_dump_start(NETLINK_GENERIC, port_id, &linux_generic_dump_operations, dump);
}
