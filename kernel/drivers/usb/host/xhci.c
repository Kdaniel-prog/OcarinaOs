/* kernel/drivers/usb/host/xhci.c — xHCI host controller: reset, command/event/transfer rings, slots, ports (see docs/drivers/usb.md). */
#include "xhci.h"
#include "hal/bus/pci.h"
#include "hal/platform/serial.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/physical/dma.h"
#include "mm/heap/heap.h"
#include "sched/sched.h"
#include "lib/locks/sleep_lock.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

#define ENODEV 19

extern volatile uint64_t tick_count;

#define XHCI_PAGE_SIZE               4096
#define XHCI_MAXIMUM_CONTROLLERS     4
#define XHCI_MAXIMUM_SLOTS           32
#define XHCI_ENDPOINT_COUNT          32
#define XHCI_RING_TRB_COUNT          (XHCI_PAGE_SIZE / 16)
#define XHCI_EVENTS_PER_POLL         64
#define XHCI_PCI_CLASS_SERIAL_BUS    0x0C
#define XHCI_PCI_SUBCLASS_USB        0x03
#define XHCI_PCI_INTERFACE_XHCI      0x30

#define XHCI_TIMEOUT_RESET_TICKS     100
#define XHCI_TIMEOUT_COMMAND_TICKS   100
#define XHCI_TIMEOUT_TRANSFER_TICKS  200
#define XHCI_TIMEOUT_PORT_RESET_TICKS 50
#define XHCI_PORT_RESET_RECOVERY_TICKS 2

/* Capability registers. */
#define XHCI_CAPABILITY_LENGTH       0x00
#define XHCI_CAPABILITY_HCSPARAMS1   0x04
#define XHCI_CAPABILITY_HCSPARAMS2   0x08
#define XHCI_CAPABILITY_HCCPARAMS1   0x10
#define XHCI_CAPABILITY_DOORBELL     0x14
#define XHCI_CAPABILITY_RUNTIME      0x18
#define XHCI_HCCPARAMS1_ADDRESS_64   (1u << 0)   /* AC64: 64-bit DMA addresses */
#define XHCI_HCCPARAMS1_CONTEXT_64   (1u << 2)
#define XHCI_HCCPARAMS1_PORT_POWER   (1u << 3)

/* Operational registers. */
#define XHCI_OPERATIONAL_USBCMD      0x00
#define XHCI_OPERATIONAL_USBSTS      0x04
#define XHCI_OPERATIONAL_CRCR        0x18
#define XHCI_CRCR_COMMAND_ABORT      (1u << 2)
#define XHCI_CRCR_RING_RUNNING       (1u << 3)
#define XHCI_OPERATIONAL_DCBAAP      0x30
#define XHCI_OPERATIONAL_CONFIG      0x38
#define XHCI_OPERATIONAL_PORTS       0x400
#define XHCI_PORT_REGISTER_STRIDE    0x10
#define XHCI_USBCMD_RUN              (1u << 0)
#define XHCI_USBCMD_RESET            (1u << 1)
#define XHCI_USBCMD_INTERRUPT_ENABLE (1u << 2)
#define XHCI_USBSTS_EVENT_INTERRUPT  (1u << 3)
#define XHCI_USBSTS_PORT_CHANGE      (1u << 4)
#define XHCI_USBSTS_HALTED           (1u << 0)
#define XHCI_USBSTS_NOT_READY        (1u << 11)
#define XHCI_USBSTS_HOST_ERROR       (1u << 12)

/* PORTSC bits; the change bits are write-1-to-clear and writing 1 to ENABLED disables the port. */
#define XHCI_PORTSC_CONNECTED        (1u << 0)
#define XHCI_PORTSC_ENABLED          (1u << 1)
#define XHCI_PORTSC_RESET            (1u << 4)
#define XHCI_PORTSC_POWER            (1u << 9)
#define XHCI_PORTSC_SPEED_SHIFT      10
#define XHCI_PORTSC_SPEED_MASK       0xFu
#define XHCI_PORTSC_RESET_CHANGE     (1u << 21)
#define XHCI_PORTSC_CHANGE_BITS      0x00FE0000u

/* Interrupter 0 (runtime registers). */
#define XHCI_RUNTIME_INTERRUPTER0    0x20
#define XHCI_INTERRUPTER_MANAGEMENT  0x00
#define XHCI_INTERRUPTER_MODERATION  0x04
#define XHCI_INTERRUPTER_PENDING     (1u << 0)
#define XHCI_INTERRUPTER_ENABLE      (1u << 1)
#define XHCI_MODERATION_ONE_MILLISECOND 4000u   /* 250 ns units: at most 1000 interrupts per second */
#define XHCI_INTERRUPTER_TABLE_SIZE  0x08
#define XHCI_INTERRUPTER_TABLE_BASE  0x10
#define XHCI_INTERRUPTER_DEQUEUE     0x18
#define XHCI_DEQUEUE_HANDLER_BUSY    (1ull << 3)

/* Extended capability: USB legacy support (BIOS to OS handoff). */
#define XHCI_EXTENDED_CAPABILITY_LEGACY 1
#define XHCI_LEGACY_BIOS_OWNED       (1u << 16)
#define XHCI_LEGACY_OS_OWNED         (1u << 24)
#define XHCI_LEGACY_SMI_ENABLES      0x0000E011u
#define XHCI_LEGACY_SMI_STATUS       0xE0000000u

/* TRB fields. */
#define TRB_CYCLE                    (1u << 0)
#define TRB_TOGGLE_CYCLE             (1u << 1)
#define TRB_INTERRUPT_ON_SHORT       (1u << 2)
#define TRB_INTERRUPT_ON_COMPLETION  (1u << 5)
#define TRB_IMMEDIATE_DATA           (1u << 6)
#define TRB_BURST_COUNT_SHIFT        7
#define TRB_BLOCK_EVENT_INTERRUPT    (1u << 9)
#define TRB_LAST_BURST_PACKET_SHIFT  16
#define TRB_START_ISOCHRONOUS_ASAP   (1u << 31)
#define TRB_DIRECTION_IN             (1u << 16)
#define TRB_TYPE(type)               ((uint32_t)(type) << 10)
#define TRB_TYPE_OF(control)         (((control) >> 10) & 0x3F)
#define TRB_SLOT(slot_id)            ((uint32_t)(slot_id) << 24)
#define TRB_ENDPOINT(index)          ((uint32_t)(index) << 16)
#define TRB_TRANSFER_TYPE_SHIFT      16
#define TRB_SETUP_LENGTH             8

enum {
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_ISOCHRONOUS = 5, TRB_LINK = 6,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_ENDPOINT = 12,
    TRB_EVALUATE_CONTEXT = 13, TRB_RESET_ENDPOINT = 14, TRB_STOP_ENDPOINT = 15, TRB_SET_DEQUEUE_POINTER = 16,
    TRB_TRANSFER_EVENT = 32, TRB_COMMAND_COMPLETION = 33, TRB_PORT_STATUS_CHANGE = 34,
};

enum { SETUP_NO_DATA = 0, SETUP_DATA_OUT = 2, SETUP_DATA_IN = 3 };

/* Context fields (slot context and endpoint context). */
#define SLOT_CONTEXT_SPEED_SHIFT     20
#define SLOT_CONTEXT_MULTIPLE_TT     (1u << 25)
#define SLOT_CONTEXT_HUB             (1u << 26)
#define SLOT_CONTEXT_ENTRIES_SHIFT   27
#define SLOT_CONTEXT_ENTRIES_MASK    (0x1Fu << SLOT_CONTEXT_ENTRIES_SHIFT)
#define SLOT_CONTEXT_ROOT_PORT_SHIFT 16
#define SLOT_CONTEXT_PORT_COUNT_SHIFT 24
#define SLOT_CONTEXT_TT_PORT_SHIFT   8
#define SLOT_CONTEXT_THINK_TIME_SHIFT 16
#define ENDPOINT_CONTEXT_STATE_MASK  0x7u
#define ENDPOINT_CONTEXT_MULT_SHIFT  8
#define ENDPOINT_CONTEXT_INTERVAL_SHIFT 16
#define ENDPOINT_CONTEXT_ESIT_HIGH_SHIFT 24
#define ENDPOINT_CONTEXT_BURST_SHIFT 8
#define ENDPOINT_CONTEXT_ERROR_COUNT (3u << 1)
#define ENDPOINT_CONTEXT_TYPE_SHIFT  3
#define ENDPOINT_CONTEXT_PACKET_SHIFT 16
#define ENDPOINT_CONTEXT_ESIT_SHIFT  16
#define CONTROL_AVERAGE_TRB_LENGTH   8
#define XHCI_MAXIMUM_INTERVAL_EXPONENT 15
#define XHCI_FRAME_EXPONENT          3      /* one 1 ms frame is 2^3 microframes of 125 µs */

enum { ENDPOINT_STATE_RUNNING = 1, ENDPOINT_STATE_HALTED = 2 };   /* endpoint context Endpoint State values */

#define ENDPOINT_TYPE_CONTROL        4
#define ENDPOINT_TYPE_IN_OFFSET      4   /* endpoint type = USB transfer type, plus 4 for IN */
#define ENDPOINT_PACKET_SIZE_MASK    0x7FF
#define USB_TRANSFER_TYPE_CONTROL    0
#define USB_TRANSFER_TYPE_ISOCHRONOUS 1
#define USB_TRANSFER_TYPE_BULK       2
#define USB_TRANSFER_TYPE_INTERRUPT  3
#define USB_ENDPOINT_DIRECTION_IN    0x80

typedef struct {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} xhci_trb_t;

typedef struct {
    uint64_t segment_base;
    uint32_t segment_size;
    uint32_t reserved;
} xhci_event_ring_segment_t;

typedef struct {
    volatile xhci_trb_t *trbs;
    uint64_t physical_address;
    uint32_t enqueue_index;
    uint32_t cycle_state;
} xhci_ring_t;

typedef struct {
    xhci_ring_t ring;
    xhci_transfer_callback_t callback;
    void *callback_context;
    uint64_t pending_trb_physical;
    uint32_t pending_length;
    uint64_t data_stage_trb_physical;
    uint32_t data_stage_residual;
    xhci_isochronous_handler_t isochronous_handler;
    void *isochronous_context;
    uint16_t max_packet_size;
    uint8_t  max_burst;
} xhci_endpoint_t;

typedef struct {
    uint8_t *device_context;
    uint64_t device_context_physical;
    uint8_t *input_context;
    uint64_t input_context_physical;
    uint8_t speed;
    uint8_t highest_endpoint_index;
    uint8_t disabling;                  /* Disable Slot is running: no new TDs */
    xhci_endpoint_t endpoints[XHCI_ENDPOINT_COUNT];
} xhci_slot_t;

struct xhci_controller {
    device_t *device;
    volatile uint8_t *capability_registers;
    volatile uint8_t *operational_registers;
    volatile uint8_t *interrupter_registers;
    volatile uint32_t *doorbells;
    uint8_t  slot_count;
    uint8_t  port_count;
    uint32_t context_size;
    uint64_t dma_limit;                 /* DMA_LIMIT_64_BIT with HCCPARAMS1.AC64, else DMA_LIMIT_32_BIT */
    uint64_t *device_context_base_array;
    uint64_t device_context_base_array_physical;
    uint64_t segment_table_physical;
    xhci_ring_t command_ring;
    volatile xhci_trb_t *event_ring;
    uint64_t event_ring_physical;
    uint32_t event_dequeue_index;
    uint32_t event_cycle_state;
    volatile int command_done;
    int      command_busy;
    uint8_t  command_completion_code;
    uint8_t  command_slot_id;
    uint64_t command_trb_physical;      /* only the completion that points at this TRB ends the running command */
    int      processing_events;
    pci_interrupt_mode_t interrupt_mode;
    uint32_t port_changes[8];
    xhci_slot_t *slots[XHCI_MAXIMUM_SLOTS + 1];
};

typedef struct {
    volatile int done;
    uint8_t  completion_code;
    uint32_t transferred_length;
} xhci_synchronous_completion_t;

static xhci_controller_t controllers[XHCI_MAXIMUM_CONTROLLERS];
static int controllers_ready = 0;

/* One queue for every waiter (USB thread, commands, synchronous transfers): event processing wakes them all. */
static wait_queue_t event_wait_queue = WAIT_QUEUE_INITIALIZER;
static volatile int interrupt_pending;     /* set by xhci_interrupt, cleared by whoever processes events next */
static volatile int events_handled;        /* events were processed: the USB thread runs class-driver deferred work */
static int polling_needed;                 /* a controller has no interrupt, so waiters re-check every tick */

/* The xHCI lock: every controller, slot, ring and callback; recursive, and dropped while its holder sleeps (docs/drivers/usb.md "Locking"). */
static sleep_lock_t xhci_sleep_lock = SLEEP_LOCK_INITIALIZER;
static thread_t *xhci_lock_owner;
static uint32_t xhci_lock_depth;

/* ── Small helpers ────────────────────────────────────────────────────────── */

static inline uint32_t register_read32(volatile uint8_t *base, uint32_t offset) {
    return *(volatile uint32_t *)(base + offset);
}

static inline void register_write32(volatile uint8_t *base, uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(base + offset) = value;
}

/* Low dword first, as the spec requires for controllers that only accept 32-bit accesses. */
static inline void register_write64(volatile uint8_t *base, uint32_t offset, uint64_t value) {
    register_write32(base, offset, (uint32_t)value);
    register_write32(base, offset + 4, (uint32_t)(value >> 32));
}

static inline uint64_t register_read64(volatile uint8_t *base, uint32_t offset) {
    return register_read32(base, offset) | (uint64_t)register_read32(base, offset + 4) << 32;
}

static void memory_zero(void *destination, size_t length) {
    volatile uint8_t *bytes = destination;
    while (length--) *bytes++ = 0;
}

void *xhci_dma_allocate(const xhci_controller_t *controller, uint64_t page_count, uint64_t *physical_out) {
    dma_buffer_t buffer;
    if (!dma_allocate(page_count, controller->dma_limit, &buffer)) return NULL;
    *physical_out = buffer.physical_address;
    return buffer.virtual_address;
}

/* ── The xHCI lock ────────────────────────────────────────────────────────── */

void xhci_lock_acquire(void) {
    thread_t *current = sched_current();
    if (__atomic_load_n(&xhci_lock_owner, __ATOMIC_RELAXED) == current) {
        xhci_lock_depth++;
        return;
    }
    sleep_lock_acquire(&xhci_sleep_lock);
    __atomic_store_n(&xhci_lock_owner, current, __ATOMIC_RELAXED);
    xhci_lock_depth = 1;
}

void xhci_lock_release(void) {
    if (--xhci_lock_depth) return;
    __atomic_store_n(&xhci_lock_owner, NULL, __ATOMIC_RELAXED);
    sleep_lock_release(&xhci_sleep_lock);
}

/* Before a sleep: lets other threads in, like the kernel lock across schedule(); returns the depth to take back. */
static uint32_t lock_drop(void) {
    if (__atomic_load_n(&xhci_lock_owner, __ATOMIC_RELAXED) != sched_current()) return 0;
    uint32_t depth = xhci_lock_depth;
    xhci_lock_depth = 1;
    xhci_lock_release();
    return depth;
}

static void lock_restore(uint32_t depth) {
    if (!depth) return;
    xhci_lock_acquire();
    xhci_lock_depth = depth;
}

static int wait_unlocked(int (*condition)(void *context), void *context, uint64_t deadline_tick) {
    uint32_t depth = lock_drop();
    int result = wait_queue_wait_timeout(&event_wait_queue, condition, context, deadline_tick);
    lock_restore(depth);
    return result;
}

void xhci_sleep_ticks(uint64_t ticks) {
    uint32_t depth = lock_drop();
    sched_sleep_until(tick_count + ticks);
    lock_restore(depth);
}

/* Controller state changes raise no event, so this re-checks once per tick. */
static int wait_for_register(volatile uint8_t *base, uint32_t offset, uint32_t mask, uint32_t expected) {
    uint64_t start = tick_count;
    while ((register_read32(base, offset) & mask) != expected) {
        if (tick_count - start >= XHCI_TIMEOUT_RESET_TICKS) return -1;
        xhci_sleep_ticks(1);
    }
    return 0;
}

static uint8_t endpoint_index_of(uint8_t endpoint_address) {
    return (uint8_t)((endpoint_address & 0x0F) * 2 + ((endpoint_address & USB_ENDPOINT_DIRECTION_IN) ? 1 : 0));
}

static volatile uint32_t *input_context_entry(xhci_controller_t *controller, xhci_slot_t *slot, uint32_t index) {
    return (volatile uint32_t *)(slot->input_context + index * controller->context_size);
}

static xhci_slot_t *slot_lookup(xhci_controller_t *controller, uint8_t slot_id) {
    return (slot_id && slot_id <= controller->slot_count) ? controller->slots[slot_id] : NULL;
}

/* ── Rings ────────────────────────────────────────────────────────────────── */

static int ring_create(const xhci_controller_t *controller, xhci_ring_t *ring) {
    ring->trbs = xhci_dma_allocate(controller, 1, &ring->physical_address);
    if (!ring->trbs) return -1;
    ring->enqueue_index = 0;
    ring->cycle_state = TRB_CYCLE;
    return 0;
}

static void ring_destroy(xhci_ring_t *ring) {
    if (!ring->trbs) return;
    dma_free(ring->physical_address, 1);
    ring->trbs = NULL;
}

static uint64_t ring_enqueue(xhci_ring_t *ring, uint64_t parameter, uint32_t status, uint32_t control) {
    volatile xhci_trb_t *trb = &ring->trbs[ring->enqueue_index];
    uint64_t trb_physical = ring->physical_address + ring->enqueue_index * sizeof(xhci_trb_t);
    trb->parameter = parameter;
    trb->status = status;
    dma_memory_barrier();
    trb->control = control | ring->cycle_state;   /* cycle bit last: it hands the TRB to the controller */
    if (++ring->enqueue_index == XHCI_RING_TRB_COUNT - 1) {
        volatile xhci_trb_t *link = &ring->trbs[ring->enqueue_index];
        link->parameter = ring->physical_address;
        link->status = 0;
        dma_memory_barrier();
        link->control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE_CYCLE | ring->cycle_state;
        ring->enqueue_index = 0;
        ring->cycle_state ^= TRB_CYCLE;
    }
    return trb_physical;
}

static uint64_t ring_dequeue_pointer(const xhci_ring_t *ring) {
    return (ring->physical_address + ring->enqueue_index * sizeof(xhci_trb_t)) | ring->cycle_state;
}

/* ── Events ───────────────────────────────────────────────────────────────── */

static void handle_transfer_event(xhci_controller_t *controller, uint64_t trb_physical, uint32_t status, uint32_t control) {
    xhci_slot_t *slot = slot_lookup(controller, (uint8_t)(control >> 24));
    uint8_t endpoint_index = (uint8_t)((control >> 16) & 0x1F);
    if (!slot || endpoint_index >= XHCI_ENDPOINT_COUNT) return;
    xhci_endpoint_t *endpoint = &slot->endpoints[endpoint_index];
    uint8_t completion_code = (uint8_t)(status >> 24);
    if (endpoint->isochronous_handler) {
        endpoint->isochronous_handler(endpoint->isochronous_context, trb_physical, completion_code, status & 0xFFFFFF);
        return;
    }
    int succeeded = completion_code == XHCI_COMPLETION_SUCCESS || completion_code == XHCI_COMPLETION_SHORT_PACKET;
    /* A success belongs to the TD's last TRB; an error may come from any TRB of the TD. */
    if (endpoint->callback && completion_code == XHCI_COMPLETION_SHORT_PACKET && trb_physical == endpoint->data_stage_trb_physical) {
        endpoint->data_stage_residual = status & 0xFFFFFF;   /* a short control data stage still runs its status stage */
        return;
    }
    if (!endpoint->callback || (succeeded && trb_physical != endpoint->pending_trb_physical)) return;
    uint32_t residual = (status & 0xFFFFFF) + endpoint->data_stage_residual;
    uint32_t transferred = residual < endpoint->pending_length ? endpoint->pending_length - residual : 0;
    xhci_transfer_callback_t callback = endpoint->callback;
    endpoint->callback = NULL;
    callback(endpoint->callback_context, completion_code, transferred);
}

static void handle_event(xhci_controller_t *controller, volatile xhci_trb_t *event) {
    uint32_t control = event->control;
    switch (TRB_TYPE_OF(control)) {
    case TRB_COMMAND_COMPLETION:
        if (event->parameter != controller->command_trb_physical) break;
        controller->command_completion_code = (uint8_t)(event->status >> 24);
        controller->command_slot_id = (uint8_t)(control >> 24);
        controller->command_done = 1;
        break;
    case TRB_TRANSFER_EVENT:
        handle_transfer_event(controller, event->parameter, event->status, control);
        break;
    case TRB_PORT_STATUS_CHANGE: {
        uint8_t port = (uint8_t)(event->parameter >> 24);
        if (port) controller->port_changes[port / 32] |= 1u << (port % 32);
        break;
    }
    default:
        break;
    }
}

static void process_events(xhci_controller_t *controller) {
    if (controller->processing_events) return;
    controller->processing_events = 1;
    int processed = 0;
    while (processed < XHCI_EVENTS_PER_POLL) {
        volatile xhci_trb_t *event = &controller->event_ring[controller->event_dequeue_index];
        if ((event->control & TRB_CYCLE) != controller->event_cycle_state) break;
        dma_memory_barrier();
        handle_event(controller, event);
        if (++controller->event_dequeue_index == XHCI_RING_TRB_COUNT) {
            controller->event_dequeue_index = 0;
            controller->event_cycle_state ^= TRB_CYCLE;
        }
        processed++;
    }
    if (processed) {
        uint64_t dequeue = controller->event_ring_physical + controller->event_dequeue_index * sizeof(xhci_trb_t);
        register_write64(controller->interrupter_registers, XHCI_INTERRUPTER_DEQUEUE, dequeue | XHCI_DEQUEUE_HANDLER_BUSY);
        events_handled = 1;
        wait_queue_wake_all(&event_wait_queue);
    }
    controller->processing_events = 0;
}

/* Acknowledges the interrupter and the controller status, then lets a waiter process the event ring. */
static void xhci_interrupt(void *context) {
    xhci_controller_t *controller = context;
    uint32_t management = register_read32(controller->interrupter_registers, XHCI_INTERRUPTER_MANAGEMENT);
    uint32_t status = register_read32(controller->operational_registers, XHCI_OPERATIONAL_USBSTS);
    if (!(management & XHCI_INTERRUPTER_PENDING) && !(status & XHCI_USBSTS_EVENT_INTERRUPT)) return;
    register_write32(controller->operational_registers, XHCI_OPERATIONAL_USBSTS,
                     status & (XHCI_USBSTS_EVENT_INTERRUPT | XHCI_USBSTS_PORT_CHANGE));
    register_write32(controller->interrupter_registers, XHCI_INTERRUPTER_MANAGEMENT, management);
    interrupt_pending = 1;
    wait_queue_wake_all(&event_wait_queue);
}

static uint64_t next_check_tick(uint64_t deadline) {
    return polling_needed ? tick_count + 1 : deadline;
}

void xhci_process_all_events(void) {
    xhci_lock_acquire();
    for (int index = 0; index < controllers_ready; index++) process_events(&controllers[index]);
    xhci_lock_release();
}

static int flag_or_interrupt(void *context) {
    return *(volatile int *)context || interrupt_pending;
}

int xhci_wait_for_flag(volatile int *flag, uint64_t timeout_ticks) {
    uint64_t deadline = tick_count + timeout_ticks;
    xhci_lock_acquire();
    for (;;) {
        interrupt_pending = 0;
        xhci_process_all_events();
        if (*flag || tick_count >= deadline) break;
        wait_unlocked(flag_or_interrupt, (void *)flag, next_check_tick(deadline));
    }
    xhci_lock_release();
    return *flag ? 0 : -1;
}

static int work_pending(void *context) {
    (void)context;
    return interrupt_pending || events_handled;
}

void xhci_wait_for_work(void) {
    wait_unlocked(work_pending, NULL, next_check_tick(0));
    interrupt_pending = 0;
    events_handled = 0;
}

void xhci_work_signal(void) {
    events_handled = 1;
    wait_queue_wake_all(&event_wait_queue);
}

/* ── Commands ─────────────────────────────────────────────────────────────── */

static int command_ring_free(void *context) {
    return !((xhci_controller_t *)context)->command_busy;
}

/* xHCI 1.2 section 4.6.1.2: Command Abort stops the command ring; a late completion of the aborted TRB then matches nothing. */
static void command_ring_abort(xhci_controller_t *controller) {
    volatile uint8_t *operational = controller->operational_registers;
    register_write64(operational, XHCI_OPERATIONAL_CRCR, XHCI_CRCR_COMMAND_ABORT);
    uint64_t deadline = tick_count + XHCI_TIMEOUT_COMMAND_TICKS;
    while ((register_read32(operational, XHCI_OPERATIONAL_CRCR) & XHCI_CRCR_RING_RUNNING) && tick_count < deadline) xhci_sleep_ticks(1);
}

/* Returns the completion code, or 0 when the command never completed (the controller may still act on it). */
static uint8_t command_run(xhci_controller_t *controller, uint64_t parameter, uint32_t control) {
    uint64_t deadline = tick_count + XHCI_TIMEOUT_COMMAND_TICKS;
    while (controller->command_busy)
        if (!wait_unlocked(command_ring_free, controller, deadline)) return 0;
    controller->command_busy = 1;
    controller->command_done = 0;
    controller->command_trb_physical = ring_enqueue(&controller->command_ring, parameter, 0, control);
    controller->doorbells[0] = 0;
    int result = xhci_wait_for_flag(&controller->command_done, XHCI_TIMEOUT_COMMAND_TICKS);
    if (result != 0) command_ring_abort(controller);
    controller->command_busy = 0;
    wait_queue_wake_all(&event_wait_queue);
    if (result != 0) {
        serial_puts("[xHCI] command timed out\n");
        return 0;
    }
    return controller->command_completion_code;
}

static int command_execute(xhci_controller_t *controller, uint64_t parameter, uint32_t control, uint8_t *slot_id_out) {
    uint8_t completion_code = command_run(controller, parameter, control);
    if (!completion_code) return -1;
    if (completion_code != XHCI_COMPLETION_SUCCESS) {
        serial_puts("[xHCI] command failed, completion code ");
        serial_put_decimal(completion_code);
        serial_puts("\n");
        return -1;
    }
    if (slot_id_out) *slot_id_out = controller->command_slot_id;
    return 0;
}

static int endpoint_dequeue_skip(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_index) {
    xhci_endpoint_t *endpoint = &controller->slots[slot_id]->endpoints[endpoint_index];
    return command_execute(controller, ring_dequeue_pointer(&endpoint->ring),
                           TRB_TYPE(TRB_SET_DEQUEUE_POINTER) | TRB_SLOT(slot_id) | TRB_ENDPOINT(endpoint_index), NULL);
}

/* A stalled or failed endpoint halts; Reset Endpoint plus a new dequeue pointer makes it usable again. */
static int endpoint_recover(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_index) {
    if (command_execute(controller, 0, TRB_TYPE(TRB_RESET_ENDPOINT) | TRB_SLOT(slot_id) | TRB_ENDPOINT(endpoint_index), NULL) != 0)
        return -1;
    return endpoint_dequeue_skip(controller, slot_id, endpoint_index);
}

/* Linux xhci_urb_dequeue: Stop Endpoint ends the timed-out TD before its buffer is reused, then the ring skips it. */
static int endpoint_cancel(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_index) {
    if (command_execute(controller, 0, TRB_TYPE(TRB_STOP_ENDPOINT) | TRB_SLOT(slot_id) | TRB_ENDPOINT(endpoint_index), NULL) != 0)
        return endpoint_recover(controller, slot_id, endpoint_index);
    return endpoint_dequeue_skip(controller, slot_id, endpoint_index);
}

/* ── Controller bring-up ──────────────────────────────────────────────────── */

static void take_ownership_from_firmware(xhci_controller_t *controller) {
    uint32_t extended_offset = (register_read32(controller->capability_registers, XHCI_CAPABILITY_HCCPARAMS1) >> 16) << 2;
    while (extended_offset) {
        uint32_t capability = register_read32(controller->capability_registers, extended_offset);
        if ((capability & 0xFF) == XHCI_EXTENDED_CAPABILITY_LEGACY) {
            register_write32(controller->capability_registers, extended_offset, capability | XHCI_LEGACY_OS_OWNED);
            if (wait_for_register(controller->capability_registers, extended_offset, XHCI_LEGACY_BIOS_OWNED, 0) != 0)
                serial_puts("[xHCI] firmware did not release the controller\n");
            uint32_t control_status = register_read32(controller->capability_registers, extended_offset + 4);
            control_status = (control_status & ~XHCI_LEGACY_SMI_ENABLES) | XHCI_LEGACY_SMI_STATUS;
            register_write32(controller->capability_registers, extended_offset + 4, control_status);
            return;
        }
        uint32_t next = (capability >> 8) & 0xFF;
        extended_offset = next ? extended_offset + (next << 2) : 0;
    }
}

static int controller_reset(xhci_controller_t *controller) {
    volatile uint8_t *operational = controller->operational_registers;
    register_write32(operational, XHCI_OPERATIONAL_USBCMD,
                     register_read32(operational, XHCI_OPERATIONAL_USBCMD) & ~XHCI_USBCMD_RUN);
    if (wait_for_register(operational, XHCI_OPERATIONAL_USBSTS, XHCI_USBSTS_HALTED, XHCI_USBSTS_HALTED) != 0) return -1;
    register_write32(operational, XHCI_OPERATIONAL_USBCMD, XHCI_USBCMD_RESET);
    if (wait_for_register(operational, XHCI_OPERATIONAL_USBCMD, XHCI_USBCMD_RESET, 0) != 0) return -1;
    return wait_for_register(operational, XHCI_OPERATIONAL_USBSTS, XHCI_USBSTS_NOT_READY, 0);
}

static uint32_t scratchpad_count(xhci_controller_t *controller) {
    uint32_t parameters = register_read32(controller->capability_registers, XHCI_CAPABILITY_HCSPARAMS2);
    return (((parameters >> 21) & 0x1F) << 5) | ((parameters >> 27) & 0x1F);
}

static uint64_t scratchpad_array_pages(uint32_t count) {
    return (count * sizeof(uint64_t) + XHCI_PAGE_SIZE - 1) / XHCI_PAGE_SIZE;
}

/* Frees the first buffer_count scratchpad buffers and the array that lists them. */
static void scratchpad_free(uint64_t array_physical, uint32_t buffer_count, uint32_t count) {
    uint64_t *array = phys_to_virt(array_physical);
    for (uint32_t index = 0; index < buffer_count; index++) dma_free(array[index], 1);
    dma_free(array_physical, scratchpad_array_pages(count));
}

static int scratchpad_create(xhci_controller_t *controller) {
    uint32_t count = scratchpad_count(controller);
    if (count == 0) return 0;
    uint64_t array_physical;
    uint64_t *array = xhci_dma_allocate(controller, scratchpad_array_pages(count), &array_physical);
    if (!array) return -1;
    for (uint32_t index = 0; index < count; index++) {
        uint64_t buffer_physical;
        if (!xhci_dma_allocate(controller, 1, &buffer_physical)) {
            scratchpad_free(array_physical, index, count);
            return -1;
        }
        array[index] = buffer_physical;
    }
    controller->device_context_base_array[0] = array_physical;
    return 0;
}

/* Points a reset controller at the command ring, the event ring and the device contexts. */
static void rings_program(xhci_controller_t *controller) {
    volatile uint8_t *operational = controller->operational_registers;
    register_write32(operational, XHCI_OPERATIONAL_CONFIG, controller->slot_count);
    register_write64(operational, XHCI_OPERATIONAL_DCBAAP, controller->device_context_base_array_physical);
    register_write64(operational, XHCI_OPERATIONAL_CRCR, controller->command_ring.physical_address | TRB_CYCLE);
    controller->event_dequeue_index = 0;
    controller->event_cycle_state = TRB_CYCLE;
    volatile uint8_t *interrupter = controller->interrupter_registers;
    register_write32(interrupter, XHCI_INTERRUPTER_TABLE_SIZE, 1);
    register_write64(interrupter, XHCI_INTERRUPTER_DEQUEUE, controller->event_ring_physical);
    register_write64(interrupter, XHCI_INTERRUPTER_TABLE_BASE, controller->segment_table_physical);
}

static int rings_create(xhci_controller_t *controller) {
    uint64_t base_array_physical = 0, segment_table_physical = 0;
    controller->device_context_base_array = xhci_dma_allocate(controller, 1, &base_array_physical);
    xhci_event_ring_segment_t *segment_table = xhci_dma_allocate(controller, 1, &segment_table_physical);
    controller->event_ring = xhci_dma_allocate(controller, 1, &controller->event_ring_physical);
    int ready = controller->device_context_base_array && segment_table && controller->event_ring;
    int scratchpad_ready = ready && scratchpad_create(controller) == 0;
    if (!scratchpad_ready || ring_create(controller, &controller->command_ring) != 0) {
        uint32_t count = scratchpad_count(controller);
        if (scratchpad_ready && count) scratchpad_free(controller->device_context_base_array[0], count, count);
        if (controller->device_context_base_array) dma_free(base_array_physical, 1);
        if (segment_table) dma_free(segment_table_physical, 1);
        if (controller->event_ring) dma_free(controller->event_ring_physical, 1);
        controller->device_context_base_array = NULL;
        controller->event_ring = NULL;
        return -1;
    }
    segment_table[0].segment_base = controller->event_ring_physical;
    segment_table[0].segment_size = XHCI_RING_TRB_COUNT;
    controller->device_context_base_array_physical = base_array_physical;
    controller->segment_table_physical = segment_table_physical;
    rings_program(controller);
    return 0;
}

static uint32_t port_register(uint8_t port) {
    return XHCI_OPERATIONAL_PORTS + (uint32_t)(port - 1) * XHCI_PORT_REGISTER_STRIDE;
}

/* PORTSC value that changes nothing when written back. */
static uint32_t port_status_neutral(uint32_t status) {
    return status & ~(XHCI_PORTSC_ENABLED | XHCI_PORTSC_RESET | XHCI_PORTSC_CHANGE_BITS);
}

static void ports_power_on(xhci_controller_t *controller) {
    int power_switchable = register_read32(controller->capability_registers, XHCI_CAPABILITY_HCCPARAMS1) & XHCI_HCCPARAMS1_PORT_POWER;
    for (uint8_t port = 1; port <= controller->port_count; port++) {
        uint32_t status = register_read32(controller->operational_registers, port_register(port));
        if (power_switchable && !(status & XHCI_PORTSC_POWER))
            register_write32(controller->operational_registers, port_register(port), port_status_neutral(status) | XHCI_PORTSC_POWER);
        controller->port_changes[port / 32] |= 1u << (port % 32);   /* first poll looks at every port */
    }
}

static int controller_run(xhci_controller_t *controller) {
    uint32_t command = XHCI_USBCMD_RUN;
    if (controller->interrupt_mode != PCI_INTERRUPT_NONE) {
        register_write32(controller->interrupter_registers, XHCI_INTERRUPTER_MODERATION, XHCI_MODERATION_ONE_MILLISECOND);
        register_write32(controller->interrupter_registers, XHCI_INTERRUPTER_MANAGEMENT, XHCI_INTERRUPTER_ENABLE | XHCI_INTERRUPTER_PENDING);
        command |= XHCI_USBCMD_INTERRUPT_ENABLE;
    }
    register_write32(controller->operational_registers, XHCI_OPERATIONAL_USBCMD, command);
    return wait_for_register(controller->operational_registers, XHCI_OPERATIONAL_USBSTS, XHCI_USBSTS_HALTED, 0);
}

static int controller_start(xhci_controller_t *controller, const pci_device_t *device) {
    pci_bar_t bar;
    if (!pci_read_bar(device, 0, &bar) || bar.is_io_space) return -1;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    volatile uint8_t *base = (volatile uint8_t *)vmm_map_mmio(bar.address, bar.size);
    if (!base) return -1;
    controller->capability_registers = base;
    controller->operational_registers = base + (register_read32(base, XHCI_CAPABILITY_LENGTH) & 0xFF);
    controller->interrupter_registers = base + (register_read32(base, XHCI_CAPABILITY_RUNTIME) & ~0x1Fu) + XHCI_RUNTIME_INTERRUPTER0;
    controller->doorbells = (volatile uint32_t *)(base + (register_read32(base, XHCI_CAPABILITY_DOORBELL) & ~0x3u));

    uint32_t structural = register_read32(base, XHCI_CAPABILITY_HCSPARAMS1);
    uint8_t slot_limit = (uint8_t)structural;
    controller->slot_count = slot_limit < XHCI_MAXIMUM_SLOTS ? slot_limit : XHCI_MAXIMUM_SLOTS;
    controller->port_count = (uint8_t)(structural >> 24);
    uint32_t capability_parameters = register_read32(base, XHCI_CAPABILITY_HCCPARAMS1);
    controller->context_size = (capability_parameters & XHCI_HCCPARAMS1_CONTEXT_64) ? 64 : 32;
    controller->dma_limit = (capability_parameters & XHCI_HCCPARAMS1_ADDRESS_64) ? DMA_LIMIT_64_BIT : DMA_LIMIT_32_BIT;

    take_ownership_from_firmware(controller);
    if (controller_reset(controller) != 0) { serial_puts("[xHCI] reset failed\n"); return -1; }
    if (rings_create(controller) != 0) { serial_puts("[xHCI] out of memory\n"); return -1; }

    controller->interrupt_mode = pci_attach_interrupt(device, xhci_interrupt, controller);
    if (controller->interrupt_mode == PCI_INTERRUPT_NONE) polling_needed = 1;
    if (controller_run(controller) != 0) return -1;
    ports_power_on(controller);

    serial_puts("[xHCI] controller ready: ");
    serial_put_decimal(controller->port_count);
    serial_puts(" ports, ");
    serial_put_decimal(controller->slot_count);
    serial_puts(" slots\n");
    return 0;
}

static int controller_probe(device_t *device) {
    if (controllers_ready >= XHCI_MAXIMUM_CONTROLLERS) return -ENODEV;
    xhci_controller_t *controller = &controllers[controllers_ready];
    memory_zero(controller, sizeof(*controller));
    if (controller_start(controller, pci_device_of(device)) != 0) return -ENODEV;
    controller->device = device;
    device->driver_data = controller;
    controllers_ready++;
    return 0;
}

static int xhci_probe(device_t *device) {
    xhci_lock_acquire();
    int result = controller_probe(device);
    xhci_lock_release();
    return result;
}

/* Linux xhci_shutdown: halt and reset the controller so it stops using the rings. */
static void xhci_shutdown(device_t *device) {
    if (controller_reset(device->driver_data) != 0) serial_puts("[xHCI] controller did not stop\n");
}

static const pci_device_id_t xhci_identifiers[] = {
    PCI_CLASS_INTERFACE_ENTRY(XHCI_PCI_CLASS_SERIAL_BUS, XHCI_PCI_SUBCLASS_USB, XHCI_PCI_INTERFACE_XHCI), PCI_TABLE_END,
};
static device_driver_t xhci_driver = {
    .name = "xhci_hcd", .bus = &pci_bus_type, .identifiers = xhci_identifiers, .probe = xhci_probe, .shutdown = xhci_shutdown,
};

int xhci_initialize(const device_power_operations_t *power) {
    xhci_driver.power = power;
    driver_register(&xhci_driver);
    return controllers_ready;
}

int xhci_controller_count(void) { return controllers_ready; }

device_t *xhci_controller_device(const xhci_controller_t *controller) { return controller->device; }
int xhci_controller_number(const xhci_controller_t *controller) { return (int)(controller - controllers) + 1; }

xhci_controller_t *xhci_controller_at(int index) {
    return (index >= 0 && index < controllers_ready) ? &controllers[index] : NULL;
}

/* ── Root hub ports ───────────────────────────────────────────────────────── */

static int port_change_next(xhci_controller_t *controller) {
    for (uint8_t port = 1; port <= controller->port_count; port++) {
        uint32_t bit = 1u << (port % 32);
        if (!(controller->port_changes[port / 32] & bit)) continue;
        controller->port_changes[port / 32] &= ~bit;
        uint32_t status = register_read32(controller->operational_registers, port_register(port));
        register_write32(controller->operational_registers, port_register(port),
                         port_status_neutral(status) | (status & XHCI_PORTSC_CHANGE_BITS));
        return port;
    }
    return 0;
}

int xhci_next_port_change(xhci_controller_t *controller) {
    xhci_lock_acquire();
    int result = port_change_next(controller);
    xhci_lock_release();
    return result;
}

int xhci_port_connected(xhci_controller_t *controller, uint8_t port) {
    return (register_read32(controller->operational_registers, port_register(port)) & XHCI_PORTSC_CONNECTED) != 0;
}

uint8_t xhci_port_speed(xhci_controller_t *controller, uint8_t port) {
    uint32_t status = register_read32(controller->operational_registers, port_register(port));
    return (uint8_t)((status >> XHCI_PORTSC_SPEED_SHIFT) & XHCI_PORTSC_SPEED_MASK);
}

/* USB 3 ports enable themselves after link training; USB 2 ports need a reset to become enabled. */
int xhci_port_reset(xhci_controller_t *controller, uint8_t port) {
    volatile uint8_t *operational = controller->operational_registers;
    uint32_t status = register_read32(operational, port_register(port));
    if (status & XHCI_PORTSC_ENABLED) return 0;
    register_write32(operational, port_register(port), port_status_neutral(status) | XHCI_PORTSC_RESET);
    uint64_t start = tick_count;
    while (!(register_read32(operational, port_register(port)) & XHCI_PORTSC_RESET_CHANGE)) {
        if (tick_count - start >= XHCI_TIMEOUT_PORT_RESET_TICKS) return -1;
        xhci_sleep_ticks(1);
    }
    status = register_read32(operational, port_register(port));
    register_write32(operational, port_register(port), port_status_neutral(status) | XHCI_PORTSC_RESET_CHANGE);
    xhci_sleep_ticks(XHCI_PORT_RESET_RECOVERY_TICKS);
    return (register_read32(operational, port_register(port)) & XHCI_PORTSC_ENABLED) ? 0 : -1;
}

/* ── Device slots ─────────────────────────────────────────────────────────── */

static void input_context_reset(xhci_controller_t *controller, xhci_slot_t *slot, uint32_t add_flags) {
    memory_zero(slot->input_context, XHCI_PAGE_SIZE);
    input_context_entry(controller, slot, 0)[1] = add_flags;
}

/* Copies the controller's current slot context into the input context so a command keeps its fields. */
static volatile uint32_t *input_slot_context_from_device(xhci_controller_t *controller, xhci_slot_t *slot) {
    volatile uint32_t *input_slot = input_context_entry(controller, slot, 1);
    volatile uint32_t *device_slot = (volatile uint32_t *)slot->device_context;
    for (int dword = 0; dword < 4; dword++) input_slot[dword] = device_slot[dword];
    input_slot[3] = 0;
    return input_slot;
}

/* A waiter or stream still using the endpoint learns of the unplug now instead of touching freed memory later. */
static void endpoint_report_gone(xhci_endpoint_t *endpoint, uint8_t completion_code) {
    xhci_transfer_callback_t callback = endpoint->callback;
    xhci_isochronous_handler_t handler = endpoint->isochronous_handler;
    endpoint->callback = NULL;
    endpoint->isochronous_handler = NULL;
    if (callback) callback(endpoint->callback_context, completion_code, 0);
    if (handler) handler(endpoint->isochronous_context, 0, completion_code, 0);
}

/* After a failed Disable Slot the controller may still read the rings and contexts, so they are never reused. */
static void slot_free(xhci_controller_t *controller, uint8_t slot_id, int stopped) {
    xhci_slot_t *slot = controller->slots[slot_id];
    if (!slot) return;
    if (!stopped) serial_puts("[xHCI] slot did not stop, keeping its DMA memory\n");
    for (int index = 0; index < XHCI_ENDPOINT_COUNT; index++) {
        endpoint_report_gone(&slot->endpoints[index], stopped ? XHCI_COMPLETION_DEVICE_GONE : XHCI_COMPLETION_DEVICE_STUCK);
        if (stopped) ring_destroy(&slot->endpoints[index].ring);
    }
    if (stopped && slot->device_context) dma_free(slot->device_context_physical, 1);
    if (stopped && slot->input_context) dma_free(slot->input_context_physical, 1);
    controller->device_context_base_array[slot_id] = 0;
    controller->slots[slot_id] = NULL;
    kfree(slot);
}

static uint8_t device_create(xhci_controller_t *controller, const xhci_device_location_t *location, uint16_t max_packet_size) {
    uint8_t slot_id = 0;
    if (command_execute(controller, 0, TRB_TYPE(TRB_ENABLE_SLOT), &slot_id) != 0 || !slot_id || slot_id > controller->slot_count) return 0;

    xhci_slot_t *slot = kmalloc(sizeof(xhci_slot_t));
    if (!slot) return 0;
    memory_zero(slot, sizeof(*slot));
    controller->slots[slot_id] = slot;
    slot->speed = location->speed;
    slot->highest_endpoint_index = 1;
    slot->device_context = xhci_dma_allocate(controller, 1, &slot->device_context_physical);
    slot->input_context = xhci_dma_allocate(controller, 1, &slot->input_context_physical);
    if (!slot->device_context || !slot->input_context || ring_create(controller, &slot->endpoints[1].ring) != 0) {
        xhci_device_destroy(controller, slot_id);
        return 0;
    }
    controller->device_context_base_array[slot_id] = slot->device_context_physical;

    input_context_reset(controller, slot, (1u << 0) | (1u << 1));
    volatile uint32_t *slot_context = input_context_entry(controller, slot, 1);
    slot_context[0] = location->route_string | ((uint32_t)location->speed << SLOT_CONTEXT_SPEED_SHIFT)
                    | (1u << SLOT_CONTEXT_ENTRIES_SHIFT) | (location->multiple_transaction_translators ? SLOT_CONTEXT_MULTIPLE_TT : 0);
    slot_context[1] = (uint32_t)location->root_port << SLOT_CONTEXT_ROOT_PORT_SHIFT;
    slot_context[2] = location->transaction_translator_slot | ((uint32_t)location->transaction_translator_port << SLOT_CONTEXT_TT_PORT_SHIFT);

    volatile uint32_t *control_endpoint = input_context_entry(controller, slot, 2);
    control_endpoint[1] = ENDPOINT_CONTEXT_ERROR_COUNT | (ENDPOINT_TYPE_CONTROL << ENDPOINT_CONTEXT_TYPE_SHIFT)
                        | ((uint32_t)max_packet_size << ENDPOINT_CONTEXT_PACKET_SHIFT);
    uint64_t dequeue = ring_dequeue_pointer(&slot->endpoints[1].ring);
    control_endpoint[2] = (uint32_t)dequeue;
    control_endpoint[3] = (uint32_t)(dequeue >> 32);
    control_endpoint[4] = CONTROL_AVERAGE_TRB_LENGTH;

    if (command_execute(controller, slot->input_context_physical, TRB_TYPE(TRB_ADDRESS_DEVICE) | TRB_SLOT(slot_id), NULL) != 0) {
        xhci_device_destroy(controller, slot_id);
        return 0;
    }
    return slot_id;
}

uint8_t xhci_device_create(xhci_controller_t *controller, const xhci_device_location_t *location, uint16_t max_packet_size) {
    xhci_lock_acquire();
    uint8_t result = device_create(controller, location, max_packet_size);
    xhci_lock_release();
    return result;
}

static void device_destroy(xhci_controller_t *controller, uint8_t slot_id) {
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    if (!slot) return;
    slot->disabling = 1;
    int stopped = command_run(controller, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(slot_id)) != 0;   /* any completion: the slot no longer runs */
    slot_free(controller, slot_id, stopped);
}

void xhci_device_destroy(xhci_controller_t *controller, uint8_t slot_id) {
    xhci_lock_acquire();
    device_destroy(controller, slot_id);
    xhci_lock_release();
}

/* ── Power (xHCI 1.2 section 4.23.2) ──────────────────────────────────────── */

int xhci_controller_suspend(xhci_controller_t *controller) {
    volatile uint8_t *operational = controller->operational_registers;
    xhci_lock_acquire();
    register_write32(operational, XHCI_OPERATIONAL_USBCMD, register_read32(operational, XHCI_OPERATIONAL_USBCMD) & ~XHCI_USBCMD_RUN);
    int result = wait_for_register(operational, XHCI_OPERATIONAL_USBSTS, XHCI_USBSTS_HALTED, XHCI_USBSTS_HALTED);
    xhci_lock_release();
    return result;
}

/* A reset controller no longer reads the old contexts and rings, so the slots are freed without commands. */
static int controller_reinitialize(xhci_controller_t *controller) {
    take_ownership_from_firmware(controller);
    if (controller_reset(controller) != 0) return -1;
    for (uint8_t slot_id = 1; slot_id <= controller->slot_count; slot_id++) slot_free(controller, slot_id, 1);
    memory_zero((void *)controller->command_ring.trbs, XHCI_PAGE_SIZE);
    memory_zero((void *)controller->event_ring, XHCI_PAGE_SIZE);
    controller->command_ring.enqueue_index = 0;
    controller->command_ring.cycle_state = TRB_CYCLE;
    controller->command_busy = 0;
    rings_program(controller);
    if (controller_run(controller) != 0) return -1;
    ports_power_on(controller);
    return 1;
}

static int controller_resume(xhci_controller_t *controller) {
    volatile uint8_t *operational = controller->operational_registers;
    uint32_t status = register_read32(operational, XHCI_OPERATIONAL_USBSTS);
    int state_kept = !(status & (XHCI_USBSTS_NOT_READY | XHCI_USBSTS_HOST_ERROR))
                  && register_read64(operational, XHCI_OPERATIONAL_DCBAAP) == controller->device_context_base_array_physical;
    if (state_kept) return controller_run(controller);
    serial_puts("[xHCI] controller lost its state in sleep, reinitializing\n");
    return controller_reinitialize(controller);
}

int xhci_controller_resume(xhci_controller_t *controller) {
    xhci_lock_acquire();
    int result = controller_resume(controller);
    xhci_lock_release();
    return result;
}

static int control_endpoint_update(xhci_controller_t *controller, uint8_t slot_id, uint16_t max_packet_size) {
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    if (!slot) return -1;
    input_context_reset(controller, slot, 1u << 1);
    volatile uint32_t *control_endpoint = input_context_entry(controller, slot, 2);
    control_endpoint[1] = ENDPOINT_CONTEXT_ERROR_COUNT | (ENDPOINT_TYPE_CONTROL << ENDPOINT_CONTEXT_TYPE_SHIFT)
                        | ((uint32_t)max_packet_size << ENDPOINT_CONTEXT_PACKET_SHIFT);
    return command_execute(controller, slot->input_context_physical, TRB_TYPE(TRB_EVALUATE_CONTEXT) | TRB_SLOT(slot_id), NULL);
}

int xhci_control_endpoint_update(xhci_controller_t *controller, uint8_t slot_id, uint16_t max_packet_size) {
    xhci_lock_acquire();
    int result = control_endpoint_update(controller, slot_id, max_packet_size);
    xhci_lock_release();
    return result;
}

typedef struct {
    uint8_t port_count;
    uint8_t multiple_transaction_translators;
    uint8_t think_time;
} hub_parameters_t;

static int device_mark_hub(xhci_controller_t *controller, uint8_t slot_id, const hub_parameters_t *hub) {
    uint8_t port_count = hub->port_count, multiple_transaction_translators = hub->multiple_transaction_translators;
    uint8_t think_time = hub->think_time;
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    if (!slot) return -1;
    input_context_reset(controller, slot, 1u << 0);
    volatile uint32_t *slot_context = input_slot_context_from_device(controller, slot);
    slot_context[0] |= SLOT_CONTEXT_HUB | (multiple_transaction_translators ? SLOT_CONTEXT_MULTIPLE_TT : 0);
    slot_context[1] = (slot_context[1] & 0x00FFFFFFu) | ((uint32_t)port_count << SLOT_CONTEXT_PORT_COUNT_SHIFT);
    slot_context[2] |= (uint32_t)think_time << SLOT_CONTEXT_THINK_TIME_SHIFT;
    return command_execute(controller, slot->input_context_physical, TRB_TYPE(TRB_CONFIGURE_ENDPOINT) | TRB_SLOT(slot_id), NULL);
}

int xhci_device_mark_hub(xhci_controller_t *controller, uint8_t slot_id, uint8_t port_count,
                         uint8_t multiple_transaction_translators, uint8_t think_time) {
    xhci_lock_acquire();
    hub_parameters_t hub = { port_count, multiple_transaction_translators, think_time };
    int result = device_mark_hub(controller, slot_id, &hub);
    xhci_lock_release();
    return result;
}

/* Converts bInterval to the xHCI exponent: 2^interval × 125 µs (Linux xhci_get_endpoint_interval). */
static uint32_t endpoint_interval(uint8_t speed, uint8_t transfer_type, uint8_t interval) {
    if (transfer_type == USB_TRANSFER_TYPE_BULK || transfer_type == USB_TRANSFER_TYPE_CONTROL) return 0;
    int microframe_units = speed == XHCI_SPEED_HIGH || speed >= XHCI_SPEED_SUPER;
    if (microframe_units || transfer_type == USB_TRANSFER_TYPE_ISOCHRONOUS) {
        uint32_t exponent = (uint32_t)(interval ? interval : 1) - 1;          /* bInterval counts 2^(bInterval-1) units */
        if (!microframe_units) exponent += XHCI_FRAME_EXPONENT;                    /* full-speed isochronous units are 1 ms frames */
        return exponent < XHCI_MAXIMUM_INTERVAL_EXPONENT ? exponent : XHCI_MAXIMUM_INTERVAL_EXPONENT;
    }
    uint32_t microframes = (uint32_t)(interval ? interval : 1) * 8;
    uint32_t exponent = 0;
    while ((2u << exponent) <= microframes) exponent++;
    return exponent < 3 ? 3 : (exponent > 10 ? 10 : exponent);
}

static void endpoint_context_fill(volatile uint32_t *context, uint8_t speed, const xhci_endpoint_configuration_t *configuration,
                                  uint64_t dequeue) {
    uint8_t transfer_type = configuration->attributes & 0x3;
    int periodic = transfer_type == USB_TRANSFER_TYPE_ISOCHRONOUS || transfer_type == USB_TRANSFER_TYPE_INTERRUPT;
    uint32_t endpoint_type = transfer_type + ((configuration->endpoint_address & USB_ENDPOINT_DIRECTION_IN) ? ENDPOINT_TYPE_IN_OFFSET : 0);
    uint32_t max_packet_size = configuration->max_packet_size & ENDPOINT_PACKET_SIZE_MASK;
    uint32_t payload = periodic ? configuration->bytes_per_interval : 0;
    context[0] = (endpoint_interval(speed, transfer_type, configuration->interval) << ENDPOINT_CONTEXT_INTERVAL_SHIFT)
               | ((uint32_t)configuration->mult << ENDPOINT_CONTEXT_MULT_SHIFT) | ((payload >> 16) << ENDPOINT_CONTEXT_ESIT_HIGH_SHIFT);
    context[1] = (transfer_type == USB_TRANSFER_TYPE_ISOCHRONOUS ? 0 : ENDPOINT_CONTEXT_ERROR_COUNT) | (endpoint_type << ENDPOINT_CONTEXT_TYPE_SHIFT)
               | ((uint32_t)configuration->max_burst << ENDPOINT_CONTEXT_BURST_SHIFT) | (max_packet_size << ENDPOINT_CONTEXT_PACKET_SHIFT);
    context[2] = (uint32_t)dequeue;
    context[3] = (uint32_t)(dequeue >> 32);
    context[4] = (periodic ? payload & 0xFFFF : max_packet_size) | ((payload & 0xFFFF) << ENDPOINT_CONTEXT_ESIT_SHIFT);
}

/* A command sleeps, and an unplug handled meanwhile frees the slot: true when slot_id still names the same slot. */
static int slot_still_present(xhci_controller_t *controller, uint8_t slot_id, const xhci_slot_t *slot) {
    return slot_lookup(controller, slot_id) == slot;
}

static int endpoint_configure(xhci_controller_t *controller, uint8_t slot_id, const xhci_endpoint_configuration_t *configuration) {
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    uint8_t endpoint_index = endpoint_index_of(configuration->endpoint_address);
    if (!slot || endpoint_index < 2) return -1;
    xhci_endpoint_t *endpoint = &slot->endpoints[endpoint_index];
    int new_ring = !endpoint->ring.trbs;
    if (new_ring && ring_create(controller, &endpoint->ring) != 0) return -1;
    uint8_t highest = endpoint_index > slot->highest_endpoint_index ? endpoint_index : slot->highest_endpoint_index;
    endpoint->max_packet_size = configuration->max_packet_size & ENDPOINT_PACKET_SIZE_MASK;
    endpoint->max_burst = configuration->max_burst;

    input_context_reset(controller, slot, (1u << 0) | (1u << endpoint_index));
    volatile uint32_t *slot_context = input_slot_context_from_device(controller, slot);
    slot_context[0] = (slot_context[0] & ~SLOT_CONTEXT_ENTRIES_MASK) | ((uint32_t)highest << SLOT_CONTEXT_ENTRIES_SHIFT);
    endpoint_context_fill(input_context_entry(controller, slot, endpoint_index + 1u), slot->speed, configuration,
                          ring_dequeue_pointer(&endpoint->ring));
    uint8_t completion_code = command_run(controller, slot->input_context_physical, TRB_TYPE(TRB_CONFIGURE_ENDPOINT) | TRB_SLOT(slot_id));
    if (!slot_still_present(controller, slot_id, slot)) return -1;
    if (completion_code == XHCI_COMPLETION_SUCCESS) {
        slot->highest_endpoint_index = highest;
        return 0;
    }
    serial_puts("[xHCI] Configure Endpoint failed, completion code ");
    serial_put_decimal(completion_code);
    serial_puts("\n");
    if (new_ring && completion_code) ring_destroy(&endpoint->ring);   /* a timed-out command may still point the controller at it */
    return -1;
}

int xhci_endpoint_configure(xhci_controller_t *controller, uint8_t slot_id, const xhci_endpoint_configuration_t *configuration) {
    xhci_lock_acquire();
    int result = endpoint_configure(controller, slot_id, configuration);
    xhci_lock_release();
    return result;
}

static xhci_endpoint_t *endpoint_lookup(const xhci_endpoint_reference_t *reference) {
    xhci_slot_t *slot = slot_lookup(reference->controller, reference->slot_id);
    uint8_t endpoint_index = endpoint_index_of(reference->endpoint_address);
    if (!slot || endpoint_index < 2 || !slot->endpoints[endpoint_index].ring.trbs) return NULL;
    return &slot->endpoints[endpoint_index];
}

static uint8_t highest_endpoint_without(const xhci_slot_t *slot, uint8_t dropped_index) {
    for (uint8_t index = XHCI_ENDPOINT_COUNT - 1; index > 1; index--)
        if (index != dropped_index && slot->endpoints[index].ring.trbs) return index;
    return 1;
}

static int endpoint_drop(const xhci_endpoint_reference_t *reference) {
    xhci_controller_t *controller = reference->controller;
    xhci_slot_t *slot = slot_lookup(controller, reference->slot_id);
    uint8_t endpoint_index = endpoint_index_of(reference->endpoint_address);
    xhci_endpoint_t *endpoint = endpoint_lookup(reference);
    if (!endpoint || endpoint->callback) return -1;
    endpoint->isochronous_handler = NULL;
    uint8_t highest = highest_endpoint_without(slot, endpoint_index);
    input_context_reset(controller, slot, 1u << 0);
    input_context_entry(controller, slot, 0)[0] = 1u << endpoint_index;   /* drop context flag */
    volatile uint32_t *slot_context = input_slot_context_from_device(controller, slot);
    slot_context[0] = (slot_context[0] & ~SLOT_CONTEXT_ENTRIES_MASK) | ((uint32_t)highest << SLOT_CONTEXT_ENTRIES_SHIFT);
    uint8_t completion_code = command_run(controller, slot->input_context_physical,
                                          TRB_TYPE(TRB_CONFIGURE_ENDPOINT) | TRB_SLOT(reference->slot_id));
    if (!slot_still_present(controller, reference->slot_id, slot)) return 0;   /* the teardown freed everything */
    if (completion_code != XHCI_COMPLETION_SUCCESS) return -1;                 /* still configured, or unknown: keep the ring */
    slot->highest_endpoint_index = highest;
    ring_destroy(&endpoint->ring);
    return 0;
}

int xhci_endpoint_drop(const xhci_endpoint_reference_t *reference) {
    xhci_lock_acquire();
    int result = endpoint_drop(reference);
    xhci_lock_release();
    return result;
}

static uint32_t endpoint_state(xhci_controller_t *controller, const xhci_slot_t *slot, uint8_t endpoint_index) {
    volatile uint32_t *context = (volatile uint32_t *)(slot->device_context + endpoint_index * controller->context_size);
    return context[0] & ENDPOINT_CONTEXT_STATE_MASK;
}

static int endpoint_stop(const xhci_endpoint_reference_t *reference) {
    xhci_controller_t *controller = reference->controller;
    uint8_t slot_id = reference->slot_id;
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    uint8_t endpoint_index = endpoint_index_of(reference->endpoint_address);
    if (!endpoint_lookup(reference)) return -1;
    uint8_t completion_code = command_run(controller, 0, TRB_TYPE(TRB_STOP_ENDPOINT) | TRB_SLOT(slot_id) | TRB_ENDPOINT(endpoint_index));
    if (!completion_code) return XHCI_TRANSFER_STUCK;
    if (!slot_still_present(controller, slot_id, slot)) return -1;
    if (completion_code != XHCI_COMPLETION_SUCCESS) {
        /* Context State Error: it had stopped (Halted, Stopped or Error) on its own; a halted one needs a reset first. */
        uint32_t state = endpoint_state(controller, slot, endpoint_index);
        if (state == ENDPOINT_STATE_RUNNING) return XHCI_TRANSFER_STUCK;
        if (state == ENDPOINT_STATE_HALTED &&
            command_execute(controller, 0, TRB_TYPE(TRB_RESET_ENDPOINT) | TRB_SLOT(slot_id) | TRB_ENDPOINT(endpoint_index), NULL) != 0)
            return -1;
        if (!slot_still_present(controller, slot_id, slot)) return -1;
    }
    return endpoint_dequeue_skip(controller, slot_id, endpoint_index) == 0 ? 0 : -1;
}

int xhci_endpoint_stop(const xhci_endpoint_reference_t *reference) {
    xhci_lock_acquire();
    int result = endpoint_stop(reference);
    xhci_lock_release();
    return result;
}

/* ── Transfers ────────────────────────────────────────────────────────────── */

static void synchronous_completion_callback(void *context, uint8_t completion_code, uint32_t transferred_length) {
    xhci_synchronous_completion_t *completion = context;
    completion->completion_code = completion_code;
    completion->transferred_length = transferred_length;
    completion->done = 1;
}

static void doorbell_ring(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_index) {
    dma_memory_barrier();
    controller->doorbells[slot_id] = endpoint_index;
}

/* The slot is looked up again after the sleep: an unplug may have freed it meanwhile. */
static int completion_wait(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_index,
                           xhci_synchronous_completion_t *completion) {
    int timed_out = xhci_wait_for_flag(&completion->done, XHCI_TIMEOUT_TRANSFER_TICKS) != 0;
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    if (!slot) return completion->completion_code == XHCI_COMPLETION_DEVICE_STUCK ? XHCI_TRANSFER_STUCK : -1;
    if (timed_out) {
        int cancelled = endpoint_cancel(controller, slot_id, endpoint_index) == 0;
        slot->endpoints[endpoint_index].callback = NULL;
        return cancelled ? -1 : XHCI_TRANSFER_STUCK;
    }
    if (completion->completion_code != XHCI_COMPLETION_SUCCESS && completion->completion_code != XHCI_COMPLETION_SHORT_PACKET) {
        endpoint_recover(controller, slot_id, endpoint_index);
        return -1;
    }
    return (int)completion->transferred_length;
}

typedef struct {
    uint8_t  request_type;
    uint8_t  request;
    uint16_t value;
    uint16_t index;
    uint16_t length;
    uint64_t buffer_physical;
} control_setup_t;

static int control_transfer(xhci_controller_t *controller, uint8_t slot_id, const control_setup_t *setup) {
    uint8_t request_type = setup->request_type, request = setup->request;
    uint16_t value = setup->value, index = setup->index, length = setup->length;
    uint64_t buffer_physical = setup->buffer_physical;
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    if (!slot || slot->endpoints[1].callback) return -1;
    xhci_endpoint_t *endpoint = &slot->endpoints[1];
    int direction_in = (request_type & USB_ENDPOINT_DIRECTION_IN) != 0;
    uint32_t transfer_type = length == 0 ? SETUP_NO_DATA : (direction_in ? SETUP_DATA_IN : SETUP_DATA_OUT);
    uint64_t setup_packet = request_type | ((uint64_t)request << 8) | ((uint64_t)value << 16)
                          | ((uint64_t)index << 32) | ((uint64_t)length << 48);

    xhci_synchronous_completion_t completion = { 0, 0, 0 };
    endpoint->callback = synchronous_completion_callback;
    endpoint->callback_context = &completion;
    endpoint->pending_length = length;
    endpoint->data_stage_residual = 0;
    endpoint->data_stage_trb_physical = 0;
    ring_enqueue(&endpoint->ring, setup_packet, TRB_SETUP_LENGTH,
                 TRB_TYPE(TRB_SETUP) | TRB_IMMEDIATE_DATA | (transfer_type << TRB_TRANSFER_TYPE_SHIFT));
    if (length)
        endpoint->data_stage_trb_physical = ring_enqueue(&endpoint->ring, buffer_physical, length, TRB_TYPE(TRB_DATA)
                                                         | TRB_INTERRUPT_ON_SHORT | (direction_in ? TRB_DIRECTION_IN : 0));
    /* The status stage runs opposite to the data stage, and IN when there is no data stage. */
    endpoint->pending_trb_physical = ring_enqueue(&endpoint->ring, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_INTERRUPT_ON_COMPLETION
                                                  | ((length && direction_in) ? 0 : TRB_DIRECTION_IN));
    doorbell_ring(controller, slot_id, 1);
    return completion_wait(controller, slot_id, 1, &completion);
}

int xhci_control_transfer(xhci_controller_t *controller, uint8_t slot_id, uint8_t request_type, uint8_t request,
                          uint16_t value, uint16_t index, uint64_t buffer_physical, uint16_t length) {
    xhci_lock_acquire();
    control_setup_t setup = { request_type, request, value, index, length, buffer_physical };
    int result = control_transfer(controller, slot_id, &setup);
    xhci_lock_release();
    return result;
}

typedef struct {
    uint8_t  endpoint_address;
    uint64_t buffer_physical;
    uint32_t length;
    xhci_transfer_callback_t callback;
    void    *context;
} transfer_t;

static int transfer_submit(xhci_controller_t *controller, uint8_t slot_id, const transfer_t *transfer) {
    uint64_t buffer_physical = transfer->buffer_physical;
    uint32_t length = transfer->length;
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    uint8_t endpoint_index = endpoint_index_of(transfer->endpoint_address);
    if (!slot || endpoint_index >= XHCI_ENDPOINT_COUNT) return -1;
    xhci_endpoint_t *endpoint = &slot->endpoints[endpoint_index];
    if (!endpoint->ring.trbs || endpoint->callback) return -1;
    endpoint->callback = transfer->callback;
    endpoint->callback_context = transfer->context;
    endpoint->pending_length = length;
    endpoint->data_stage_trb_physical = 0;
    endpoint->data_stage_residual = 0;
    endpoint->pending_trb_physical = ring_enqueue(&endpoint->ring, buffer_physical, length,
                                                  TRB_TYPE(TRB_NORMAL) | TRB_INTERRUPT_ON_COMPLETION | TRB_INTERRUPT_ON_SHORT);
    doorbell_ring(controller, slot_id, endpoint_index);
    return 0;
}

int xhci_transfer_submit(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                         uint64_t buffer_physical, uint32_t length, xhci_transfer_callback_t callback, void *context) {
    xhci_lock_acquire();
    transfer_t transfer = { endpoint_address, buffer_physical, length, callback, context };
    int result = transfer_submit(controller, slot_id, &transfer);
    xhci_lock_release();
    return result;
}

int xhci_transfer_wait(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                       uint64_t buffer_physical, uint32_t length) {
    xhci_synchronous_completion_t completion = { 0, 0, 0 };
    xhci_lock_acquire();
    transfer_t transfer = { endpoint_address, buffer_physical, length, synchronous_completion_callback, &completion };
    int result = transfer_submit(controller, slot_id, &transfer);
    if (result == 0) result = completion_wait(controller, slot_id, endpoint_index_of(endpoint_address), &completion);
    xhci_lock_release();
    return result;
}

/* The callback is cleared even when the stop failed: the caller then must never reuse the buffer. */
static int transfer_cancel(const xhci_endpoint_reference_t *reference) {
    xhci_endpoint_t *endpoint = endpoint_lookup(reference);
    if (!endpoint || !endpoint->callback) return 0;
    int cancelled = endpoint_cancel(reference->controller, reference->slot_id, endpoint_index_of(reference->endpoint_address)) == 0;
    endpoint = endpoint_lookup(reference);
    if (endpoint) endpoint->callback = NULL;
    return cancelled || !endpoint ? 0 : XHCI_TRANSFER_STUCK;
}

int xhci_transfer_cancel(const xhci_endpoint_reference_t *reference) {
    xhci_lock_acquire();
    int result = transfer_cancel(reference);
    xhci_lock_release();
    return result;
}

static int endpoint_recover_by_address(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address) {
    uint8_t endpoint_index = endpoint_index_of(endpoint_address);
    xhci_slot_t *slot = slot_lookup(controller, slot_id);
    if (!slot || endpoint_index >= XHCI_ENDPOINT_COUNT || !slot->endpoints[endpoint_index].ring.trbs) return -1;
    return endpoint_recover(controller, slot_id, endpoint_index);
}

int xhci_endpoint_recover(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address) {
    xhci_lock_acquire();
    int result = endpoint_recover_by_address(controller, slot_id, endpoint_address);
    xhci_lock_release();
    return result;
}

/* ── Isochronous transfers ────────────────────────────────────────────────── */

static int isochronous_attach(const xhci_endpoint_reference_t *reference, xhci_isochronous_handler_t handler, void *context) {
    xhci_endpoint_t *endpoint = endpoint_lookup(reference);
    if (!endpoint || endpoint->callback || endpoint->isochronous_handler) return -1;
    endpoint->isochronous_handler = handler;
    endpoint->isochronous_context = context;
    return 0;
}

int xhci_isochronous_attach(const xhci_endpoint_reference_t *reference, xhci_isochronous_handler_t handler, void *context) {
    xhci_lock_acquire();
    int result = isochronous_attach(reference, handler, context);
    xhci_lock_release();
    return result;
}

/* xHCI 1.2 section 4.11.2.3: Transfer Burst Count and Transfer Last Burst Packet Count of a one-interval TD. */
static uint32_t isochronous_burst_fields(uint8_t speed, const xhci_endpoint_t *endpoint, uint32_t length) {
    uint32_t packet_size = endpoint->max_packet_size ? endpoint->max_packet_size : 1;
    uint32_t packets = (length + packet_size - 1) / packet_size;
    if (!packets) packets = 1;                     /* a zero-length TD still moves one packet */
    uint32_t burst_count = 0, last_burst_packets = packets - 1;
    if (speed >= XHCI_SPEED_SUPER) {
        uint32_t burst = endpoint->max_burst + 1u;
        burst_count = (packets + burst - 1) / burst - 1;
        last_burst_packets = packets % burst ? packets % burst - 1 : endpoint->max_burst;
    }
    return (burst_count << TRB_BURST_COUNT_SHIFT) | (last_burst_packets << TRB_LAST_BURST_PACKET_SHIFT);
}

static uint64_t isochronous_queue(const xhci_endpoint_reference_t *reference, uint64_t buffer_physical, uint32_t length, int interrupt) {
    xhci_slot_t *slot = slot_lookup(reference->controller, reference->slot_id);
    xhci_endpoint_t *endpoint = endpoint_lookup(reference);
    if (!endpoint || slot->disabling || !endpoint->isochronous_handler) return 0;
    int direction_in = (reference->endpoint_address & USB_ENDPOINT_DIRECTION_IN) != 0;
    uint32_t control = TRB_TYPE(TRB_ISOCHRONOUS) | TRB_INTERRUPT_ON_COMPLETION | TRB_START_ISOCHRONOUS_ASAP
                     | isochronous_burst_fields(slot->speed, endpoint, length)
                     | (direction_in ? TRB_INTERRUPT_ON_SHORT : 0) | (interrupt ? 0 : TRB_BLOCK_EVENT_INTERRUPT);
    uint64_t trb_physical = ring_enqueue(&endpoint->ring, buffer_physical, length, control);
    doorbell_ring(reference->controller, reference->slot_id, endpoint_index_of(reference->endpoint_address));
    return trb_physical;
}

uint64_t xhci_isochronous_queue(const xhci_endpoint_reference_t *reference, uint64_t buffer_physical, uint32_t length, int interrupt) {
    xhci_lock_acquire();
    uint64_t result = isochronous_queue(reference, buffer_physical, length, interrupt);
    xhci_lock_release();
    return result;
}
