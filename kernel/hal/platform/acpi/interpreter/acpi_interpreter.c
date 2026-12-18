/* kernel/hal/platform/acpi/interpreter/acpi_interpreter.c — uACPI host functions on kernel primitives and the boot-time namespace load (see docs/drivers/platform.md). */
#include "acpi_interpreter.h"
#include "hal/platform/limine/limine_requests.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/spinlock.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "sched/sched.h"
#include "core/kernel_services.h"
#include <uacpi/kernel_api.h>
#include <uacpi/osi.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#define ACPI_WAIT_FOREVER        0xFFFF
#define ACPI_ISA_IRQ_COUNT       16
#define ACPI_PORT_LIMIT          0x10000
#define NANOSECONDS_PER_MILLISECOND 1000000ull
#define ACPI_BOOTSTRAP_CPU_MASK  1ull

typedef struct {
    uint32_t     units;
    wait_queue_t waiters;
} acpi_semaphore_t;

typedef struct {
    uacpi_interrupt_handler handler;
    uacpi_handle            context;
    io_apic_line_t          line;
    uint8_t                 vector;
} acpi_interrupt_t;

static int interpreter_ready;
static spinlock_t work_lock = SPINLOCK_INITIALIZER;
static acpi_work_t *work_head, *work_tail;
static uint32_t work_outstanding;          // scheduled and not finished yet
static uint32_t interrupts_running;
static wait_queue_t work_idle_queue = WAIT_QUEUE_INITIALIZER;
static wait_queue_t work_ready_queue = WAIT_QUEUE_INITIALIZER;

int acpi_interpreter_ready(void) { return interpreter_ready; }

static uint64_t milliseconds_to_ticks(uint64_t milliseconds) {
    return (milliseconds * NANOSECONDS_PER_MILLISECOND + SYSTEM_TIMER_NANOSECONDS_PER_TICK - 1) / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
}

/* ── Tables, memory and logging ───────────────────────────────────────── */

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address) {
    struct limine_rsdp_response *response = limine_rsdp_request.response;
    if (!response || !response->address) return UACPI_STATUS_NOT_FOUND;
    *out_rsdp_address = (uacpi_phys_addr)(uintptr_t)response->address;   // physical in base revision 3
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr address, uacpi_size length) {
    return vmm_map_firmware_region(address, length);
}

/* HHDM mappings sit at a fixed address per page, so keeping them leaks no address space. */
void uacpi_kernel_unmap(void *address, uacpi_size length) {
    (void)address;
    (void)length;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *text) {
    serial_puts(level == UACPI_LOG_ERROR ? "[ACPI] error: " : level == UACPI_LOG_WARN ? "[ACPI] warning: " : "[ACPI] ");
    serial_puts(text);
}

void *uacpi_kernel_alloc(uacpi_size size) { return kmalloc(size); }

void uacpi_kernel_free(void *memory) { kfree(memory); }

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *request) {
    if (request->type == UACPI_FIRMWARE_REQUEST_TYPE_FATAL) serial_puts("[ACPI] error: the firmware executed an AML Fatal operator\n");
    return UACPI_STATUS_OK;
}

/* ── PCI configuration space and I/O ports ────────────────────────────── */

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle *out_handle) {
    if (address.segment != 0) return UACPI_STATUS_NOT_FOUND;
    pci_device_t *device = kmalloc(sizeof(pci_device_t));
    if (!device) return UACPI_STATUS_OUT_OF_MEMORY;
    *device = (pci_device_t){ .bus = address.bus, .device = address.device, .function = address.function };
    *out_handle = device;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) { kfree(handle); }

uacpi_status uacpi_kernel_pci_read8(uacpi_handle device, uacpi_size offset, uacpi_u8 *value) {
    *value = pci_configuration_read8(device, (uint16_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle device, uacpi_size offset, uacpi_u16 *value) {
    *value = pci_configuration_read16(device, (uint16_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle device, uacpi_size offset, uacpi_u32 *value) {
    *value = pci_configuration_read32(device, (uint16_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle device, uacpi_size offset, uacpi_u8 value) {
    pci_configuration_write8(device, (uint16_t)offset, value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle device, uacpi_size offset, uacpi_u16 value) {
    pci_configuration_write16(device, (uint16_t)offset, value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle device, uacpi_size offset, uacpi_u32 value) {
    pci_configuration_write32(device, (uint16_t)offset, value);
    return UACPI_STATUS_OK;
}

/* The handle is the base port itself: x86 port I/O needs no mapping. */
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size length, uacpi_handle *out_handle) {
    if (base + length > ACPI_PORT_LIMIT) return UACPI_STATUS_INVALID_ARGUMENT;
    *out_handle = (uacpi_handle)(uintptr_t)base;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) { (void)handle; }

static uint16_t acpi_port(uacpi_handle handle, uacpi_size offset) { return (uint16_t)((uintptr_t)handle + offset); }

uacpi_status uacpi_kernel_io_read8(uacpi_handle handle, uacpi_size offset, uacpi_u8 *out_value) {
    *out_value = port_read8(acpi_port(handle, offset));
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read16(uacpi_handle handle, uacpi_size offset, uacpi_u16 *out_value) {
    *out_value = port_read16(acpi_port(handle, offset));
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read32(uacpi_handle handle, uacpi_size offset, uacpi_u32 *out_value) {
    *out_value = port_read32(acpi_port(handle, offset));
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write8(uacpi_handle handle, uacpi_size offset, uacpi_u8 in_value) {
    port_write8(acpi_port(handle, offset), in_value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write16(uacpi_handle handle, uacpi_size offset, uacpi_u16 in_value) {
    port_write16(acpi_port(handle, offset), in_value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write32(uacpi_handle handle, uacpi_size offset, uacpi_u32 in_value) {
    port_write32(acpi_port(handle, offset), in_value);
    return UACPI_STATUS_OK;
}

/* ── Time, threads and locks ──────────────────────────────────────────── */

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) { return system_timer_nanoseconds(); }

/* AML Stall is limited to 100 microseconds, so the busy wait the specification asks for stays short. */
void uacpi_kernel_stall(uacpi_u8 microseconds) { system_timer_delay_microseconds(microseconds); }

void uacpi_kernel_sleep(uacpi_u64 milliseconds) { sched_sleep_until(tick_count + milliseconds_to_ticks(milliseconds)); }

uacpi_thread_id uacpi_kernel_get_thread_id(void) { return sched_current(); }

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) { return interrupts_save_and_disable(); }

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) { interrupts_restore(state); }

uacpi_handle uacpi_kernel_create_spinlock(void) {
    spinlock_t *lock = kmalloc(sizeof(spinlock_t));
    if (lock) *lock = (spinlock_t)SPINLOCK_INITIALIZER;
    return lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle lock) { kfree(lock); }

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle lock) { return spinlock_acquire_save(lock); }

void uacpi_kernel_unlock_spinlock(uacpi_handle lock, uacpi_cpu_flags flags) { spinlock_release_restore(lock, flags); }

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
    acpi_semaphore_t *semaphore = kmalloc(sizeof(acpi_semaphore_t));
    if (semaphore) *semaphore = (acpi_semaphore_t){ initial_units, WAIT_QUEUE_INITIALIZER };
    return semaphore;
}

void uacpi_kernel_free_semaphore(uacpi_handle semaphore) { kfree(semaphore); }

/* Runs as the wait condition under the wait-queue lock, so taking the unit is the wake-up test itself. */
static int semaphore_take(void *context) {
    acpi_semaphore_t *semaphore = context;
    uint32_t units = __atomic_load_n(&semaphore->units, __ATOMIC_RELAXED);
    while (units)
        if (__atomic_compare_exchange_n(&semaphore->units, &units, units - 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout) {
    acpi_semaphore_t *semaphore = handle;
    if (timeout == 0) return semaphore_take(semaphore) ? UACPI_STATUS_OK : UACPI_STATUS_TIMEOUT;
    if (timeout == ACPI_WAIT_FOREVER) {
        wait_queue_wait(&semaphore->waiters, semaphore_take, semaphore);
        return UACPI_STATUS_OK;
    }
    uint64_t deadline = tick_count + milliseconds_to_ticks(timeout);
    return wait_queue_wait_timeout(&semaphore->waiters, semaphore_take, semaphore, deadline) ? UACPI_STATUS_OK : UACPI_STATUS_TIMEOUT;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
    acpi_semaphore_t *semaphore = handle;
    __atomic_add_fetch(&semaphore->units, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&semaphore->waiters);
}

/* ── Interrupts and deferred work ─────────────────────────────────────── */

static void acpi_interrupt_dispatch(void *context) {
    acpi_interrupt_t *interrupt = context;
    __atomic_add_fetch(&interrupts_running, 1, __ATOMIC_ACQ_REL);
    interrupt->handler(interrupt->context);
    __atomic_sub_fetch(&interrupts_running, 1, __ATOMIC_ACQ_REL);
    wait_queue_wake_all(&work_idle_queue);
}

/* The SCI is level-triggered and active-low unless the MADT overrides it (ACPI 6.5 section 5.2.15.5). */
uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle context,
                                                    uacpi_handle *out_irq_handle) {
    acpi_interrupt_t *interrupt = kmalloc(sizeof(acpi_interrupt_t));
    if (!interrupt) return UACPI_STATUS_OUT_OF_MEMORY;
    *interrupt = (acpi_interrupt_t){ handler, context, { irq, 1, 1 }, 0 };
    if (irq < ACPI_ISA_IRQ_COUNT) io_apic_override_line((uint8_t)irq, &interrupt->line);
    int vector = idt_allocate_vector(acpi_interrupt_dispatch, interrupt);
    if (vector < 0) {
        kfree(interrupt);
        return UACPI_STATUS_INTERNAL_ERROR;
    }
    interrupt->vector = (uint8_t)vector;
    io_apic_route_line(&interrupt->line, interrupt->vector);
    *out_irq_handle = interrupt;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler, uacpi_handle irq_handle) {
    (void)handler;
    acpi_interrupt_t *interrupt = irq_handle;
    io_apic_mask_line(&interrupt->line);
    idt_register_handler(interrupt->vector, NULL, NULL);
    kfree(interrupt);
    return UACPI_STATUS_OK;
}

uacpi_handle uacpi_kernel_create_work_item(void) { return kmalloc(sizeof(acpi_work_t)); }

void uacpi_kernel_free_work_item(uacpi_handle work_item) { kfree(work_item); }

void acpi_work_schedule(acpi_work_t *work) {
    work->next = NULL;
    uint64_t flags = spinlock_acquire_save(&work_lock);
    if (work_tail) work_tail->next = work; else __atomic_store_n(&work_head, work, __ATOMIC_RELEASE);
    work_tail = work;
    work_outstanding++;
    spinlock_release_restore(&work_lock, flags);
    wait_queue_wake_all(&work_ready_queue);
}

/* Every item runs on the bootstrap CPU, where uACPI wants GPE methods to avoid SMI firmware bugs. */
void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle work_item, uacpi_work_handler handler, uacpi_handle context) {
    (void)type;
    acpi_work_t *work = work_item;
    work->handler = handler;
    work->context = context;
    acpi_work_schedule(work);
}

static acpi_work_t *work_take(void) {
    uint64_t flags = spinlock_acquire_save(&work_lock);
    acpi_work_t *work = work_head;
    if (work) {
        __atomic_store_n(&work_head, work->next, __ATOMIC_RELEASE);
        if (!work_head) work_tail = NULL;
    }
    spinlock_release_restore(&work_lock, flags);
    return work;
}

static int work_available(void *context) {
    (void)context;
    return __atomic_load_n(&work_head, __ATOMIC_ACQUIRE) != NULL;
}

/* AML may sleep or wait for the embedded controller, so it gets its own thread instead of the kernel services thread. */
static void acpi_work_thread(void) {
    for (;;) {
        wait_queue_wait(&work_ready_queue, work_available, NULL);
        acpi_work_t *work;
        while ((work = work_take())) {
            // The handler may free or reschedule its item, so nothing reads it afterwards.
            void (*handler)(void *context) = work->handler;
            handler(work->context);
            __atomic_sub_fetch(&work_outstanding, 1, __ATOMIC_ACQ_REL);
            wait_queue_wake_all(&work_idle_queue);
        }
    }
}

static int interrupts_idle(void *context) {
    (void)context;
    return __atomic_load_n(&interrupts_running, __ATOMIC_ACQUIRE) == 0;
}

static int work_idle(void *context) {
    (void)context;
    return __atomic_load_n(&work_outstanding, __ATOMIC_ACQUIRE) == 0;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    wait_queue_wait(&work_idle_queue, interrupts_idle, NULL);
    wait_queue_wait(&work_idle_queue, work_idle, NULL);
    return UACPI_STATUS_OK;
}

/* ── Boot ─────────────────────────────────────────────────────────────── */

static uacpi_iteration_decision count_object(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)node;
    (void)depth;
    (*(uint64_t *)user)++;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* Linux answers these _OSI feature strings besides the Windows ones uACPI enables by default (drivers/acpi/osi.c). */
static void enable_linux_host_interfaces(void) {
    static const uacpi_host_interface interfaces[] = {
        UACPI_HOST_INTERFACE_MODULE_DEVICE, UACPI_HOST_INTERFACE_PROCESSOR_DEVICE,
        UACPI_HOST_INTERFACE_3_0_SCP_EXTENSIONS, UACPI_HOST_INTERFACE_PROCESSOR_AGGREGATOR_DEVICE,
    };
    for (uint64_t index = 0; index < sizeof(interfaces) / sizeof(interfaces[0]); index++) uacpi_enable_host_interface(interfaces[index]);
}

static void start_work_thread(void) {
    thread_t *thread = kernel_thread_start_lock_free(acpi_work_thread);
    if (thread) sched_set_affinity(thread, ACPI_BOOTSTRAP_CPU_MASK);
}

void acpi_interpreter_initialize(void) {
    uacpi_status status = uacpi_initialize(0);
    if (status == UACPI_STATUS_OK) {
        enable_linux_host_interfaces();
        start_work_thread();
        status = uacpi_namespace_load();
    }
    if (status == UACPI_STATUS_OK) {
        acpi_embedded_controller_initialize();   // _INI and _REG may already read the controller
        status = uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
    }
    if (status == UACPI_STATUS_OK) status = uacpi_namespace_initialize();
    if (status != UACPI_STATUS_OK) {
        serial_puts("[ACPI] AML interpreter unavailable (");
        serial_puts(uacpi_status_to_string(status));
        serial_puts("), PCI INTx uses the firmware interrupt lines\n");
        return;
    }
    uint64_t object_count = 0;
    uacpi_namespace_for_each_child(uacpi_namespace_root(), count_object, NULL, UACPI_OBJECT_ANY_BIT, UACPI_MAX_DEPTH_ANY, &object_count);
    interpreter_ready = 1;
    serial_puts("[ACPI] namespace loaded (");
    serial_put_decimal(object_count);
    serial_puts(" objects), interrupt model IOAPIC\n");
}
