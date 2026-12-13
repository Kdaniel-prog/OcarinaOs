#include "idt.h"
#include "local_apic.h"
#include "spinlock.h"
#include "exception_table.h"
#include "gdt.h"
#include "mm/kernel_stack.h"
#include "lib/random.h"
#include "platform/serial.h"
#include <stdint.h>
#include <stddef.h>

#define IDT_ENTRIES 256
#define KERNEL_CS   0x08
#define IDT_FIRST_DEVICE_VECTOR      32
#define IDT_GATE_INTERRUPT_KERNEL    0x8E
#define EXCEPTION_NMI                2
#define EXCEPTION_DOUBLE_FAULT       8
#define EXCEPTION_PAGE_FAULT         14
#define EXCEPTION_MACHINE_CHECK      18

typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} idt_entry_t;

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} idtr_t;

static idt_entry_t idt[IDT_ENTRIES];
static idtr_t      idtr;

typedef struct {
    interrupt_handler_t handler;
    void *context;
} interrupt_registration_t;

static interrupt_registration_t interrupt_registrations[IDT_ENTRIES];
static spinlock_t interrupt_registration_lock = SPINLOCK_INITIALIZER;

// ── Exception names ───────────────────────────────────────────────────────────

static const char *exc_names[32] = {
    "#DE Divide-by-Zero",       "#DB Debug",
    "NMI",                      "#BP Breakpoint",
    "#OF Overflow",             "#BR Bound Range",
    "#UD Invalid Opcode",       "#NM Device Not Available",
    "#DF Double Fault",         "Coprocessor Segment Overrun",
    "#TS Invalid TSS",          "#NP Segment Not Present",
    "#SS Stack-Segment Fault",  "#GP General Protection Fault",
    "#PF Page Fault",           "Reserved-15",
    "#MF x87 FP Exception",     "#AC Alignment Check",
    "#MC Machine Check",        "#XM SIMD FP Exception",
    "#VE Virtualization",       "#CP Control Protection",
    "Res-22","Res-23","Res-24","Res-25","Res-26","Res-27","Res-28","Res-29",
    "#SX Security Exception",   "Reserved-31"
};

static exception_hook_t exception_hook;

void idt_set_exception_hook(exception_hook_t hook) {
    exception_hook = hook;
}

static void serial_hex64(uint64_t value) {
    static const char hex[] = "0123456789ABCDEF";
    char digits[17];
    for (int digit = 15; digit >= 0; digit--) { digits[digit] = hex[value & 0xF]; value >>= 4; }
    digits[16] = '\0';
    serial_puts(digits);
}

// Called from isr_common in hal/cpu/irq.asm with CR2 read at entry; returns only when the exception was resolved.
static void __attribute__((noreturn)) halt_forever(void) {
    serial_puts("[EXCEPTION] System halted.\n");
    __asm__ volatile ("cli");
    for (;;) __asm__ volatile ("hlt");
}

/* A kernel #PF in a guard page, or the #DF it turns into when RSP itself is there (CR2 keeps the address). */
static void report_stack_overflow(const trap_frame_t *frame, uint64_t fault_address) {
    int overflow = (frame->vector == EXCEPTION_PAGE_FAULT || frame->vector == EXCEPTION_DOUBLE_FAULT) &&
                   !TRAP_FRAME_USER_MODE(frame) && kernel_stack_guard_hit(fault_address);
    if (!overflow) return;
    serial_puts("\n[EXCEPTION] kernel stack overflow  cr2=0x");
    serial_hex64(fault_address);
    serial_puts("\n");
    if (kernel_stack_overflow_expected) serial_puts("OCARINA-STACK-GUARD-OK\n");
    halt_forever();
}

void exception_dispatch(trap_frame_t *frame, uint64_t fault_address) {
    report_stack_overflow(frame, fault_address);
    int fatal = frame->vector == EXCEPTION_NMI || frame->vector == EXCEPTION_DOUBLE_FAULT ||
                frame->vector == EXCEPTION_MACHINE_CHECK;
    if (!fatal && exception_hook && exception_hook(frame, fault_address)) return;
    if (!fatal && !TRAP_FRAME_USER_MODE(frame) && exception_table_fixup(frame)) return;

    serial_puts("\n[EXCEPTION] ");
    if (frame->vector < 32) serial_puts(exc_names[frame->vector]);
    serial_puts("  vec=0x");  serial_hex64(frame->vector);
    serial_puts("  err=0x");  serial_hex64(frame->error_code);
    serial_puts("  rip=0x");  serial_hex64(frame->rip);
    serial_puts("  cs=0x");   serial_hex64(frame->cs);
    if (frame->vector == EXCEPTION_PAGE_FAULT) { serial_puts("  cr2=0x"); serial_hex64(fault_address); }
    serial_puts("\n");
    halt_forever();
}

// ── Gate setup ────────────────────────────────────────────────────────────────

/* #DF, NMI and #MC run on per-CPU IST stacks: they can strike with RSP in a guard page or still on a user stack. */
static uint8_t interrupt_stack_slot(int vector) {
    switch (vector) {
    case EXCEPTION_DOUBLE_FAULT:  return GDT_IST_DOUBLE_FAULT;
    case EXCEPTION_NMI:           return GDT_IST_NMI;
    case EXCEPTION_MACHINE_CHECK: return GDT_IST_MACHINE_CHECK;
    default:                      return 0;
    }
}

static void idt_set_gate(uint8_t vector, const void *handler) {
    uint64_t address = (uint64_t)handler;
    idt[vector].offset_low  = (uint16_t)(address & 0xFFFF);
    idt[vector].selector    = KERNEL_CS;
    idt[vector].ist         = interrupt_stack_slot(vector);
    idt[vector].type_attr   = IDT_GATE_INTERRUPT_KERNEL;
    idt[vector].offset_mid  = (uint16_t)((address >> 16) & 0xFFFF);
    idt[vector].offset_high = (uint32_t)((address >> 32) & 0xFFFFFFFF);
    idt[vector].reserved    = 0;
}

// ── Device interrupt registration and dispatch ───────────────────────────────

void idt_register_handler(uint8_t vector, interrupt_handler_t handler, void *context) {
    uint64_t flags = spinlock_acquire_save(&interrupt_registration_lock);
    interrupt_registrations[vector].context = context;
    interrupt_registrations[vector].handler = handler;
    spinlock_release_restore(&interrupt_registration_lock, flags);
}

int idt_allocate_vector(interrupt_handler_t handler, void *context) {
    int allocated_vector = -1;
    uint64_t flags = spinlock_acquire_save(&interrupt_registration_lock);
    for (int vector = IDT_VECTOR_DYNAMIC_FIRST; vector <= IDT_VECTOR_DYNAMIC_LAST; vector++) {
        if (interrupt_registrations[vector].handler) continue;
        interrupt_registrations[vector].context = context;
        interrupt_registrations[vector].handler = handler;
        allocated_vector = vector;
        break;
    }
    spinlock_release_restore(&interrupt_registration_lock, flags);
    return allocated_vector;
}

/* Called from interrupt_common in irq.asm for vectors 32-255. */
void interrupt_dispatch(trap_frame_t *frame) {
    uint64_t vector = frame->vector;
    if (vector == IDT_VECTOR_SPURIOUS) return;
    random_add_interrupt_entropy(vector);
    interrupt_registration_t *registration = &interrupt_registrations[vector];
    if (registration->handler) registration->handler(registration->context);
    local_apic_end_of_interrupt();
}

// ── Init ──────────────────────────────────────────────────────────────────────

extern void isr_stub_0(void);  extern void isr_stub_1(void);
extern void isr_stub_2(void);  extern void isr_stub_3(void);
extern void isr_stub_4(void);  extern void isr_stub_5(void);
extern void isr_stub_6(void);  extern void isr_stub_7(void);
extern void isr_stub_8(void);  extern void isr_stub_9(void);
extern void isr_stub_10(void); extern void isr_stub_11(void);
extern void isr_stub_12(void); extern void isr_stub_13(void);
extern void isr_stub_14(void); extern void isr_stub_15(void);
extern void isr_stub_16(void); extern void isr_stub_17(void);
extern void isr_stub_18(void); extern void isr_stub_19(void);
extern void isr_stub_20(void); extern void isr_stub_21(void);
extern void isr_stub_22(void); extern void isr_stub_23(void);
extern void isr_stub_24(void); extern void isr_stub_25(void);
extern void isr_stub_26(void); extern void isr_stub_27(void);
extern void isr_stub_28(void); extern void isr_stub_29(void);
extern void isr_stub_30(void); extern void isr_stub_31(void);

static void *isr_stubs[32] = {
    isr_stub_0,  isr_stub_1,  isr_stub_2,  isr_stub_3,
    isr_stub_4,  isr_stub_5,  isr_stub_6,  isr_stub_7,
    isr_stub_8,  isr_stub_9,  isr_stub_10, isr_stub_11,
    isr_stub_12, isr_stub_13, isr_stub_14, isr_stub_15,
    isr_stub_16, isr_stub_17, isr_stub_18, isr_stub_19,
    isr_stub_20, isr_stub_21, isr_stub_22, isr_stub_23,
    isr_stub_24, isr_stub_25, isr_stub_26, isr_stub_27,
    isr_stub_28, isr_stub_29, isr_stub_30, isr_stub_31,
};

extern const uint64_t interrupt_stub_table[IDT_ENTRIES - IDT_FIRST_DEVICE_VECTOR];

void idt_load(void) {
    __asm__ volatile ("lidt %0" :: "m"(idtr));
}

void idt_initialize(void) {
    for (int vector = 0; vector < IDT_FIRST_DEVICE_VECTOR; vector++)
        idt_set_gate((uint8_t)vector, isr_stubs[vector]);
    for (int vector = IDT_FIRST_DEVICE_VECTOR; vector < IDT_ENTRIES; vector++)
        idt_set_gate((uint8_t)vector, (const void *)interrupt_stub_table[vector - IDT_FIRST_DEVICE_VECTOR]);

    idtr.limit = sizeof(idt) - 1;
    idtr.base  = (uint64_t)&idt;
    idt_load();

    serial_puts("[IDT] Initialized.\n");
}
