#include "idt.h"
#include "platform/serial.h"
#include <stdint.h>
#include <stddef.h>

#define IDT_ENTRIES 256
#define KERNEL_CS   0x08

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

static irq_handler_t handlers[IDT_ENTRIES];

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" :: "a"(val), "Nd"(port));
}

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

// Called from isr_common in hal/irq.asm
void exception_handler(uint64_t vec, uint64_t err, uint64_t rip, uint64_t cs) {
    static const char hex[] = "0123456789ABCDEF";
    char buf[19];

    /* For page faults, read CR2 (faulting virtual address) immediately */
    uint64_t cr2 = 0;
    if (vec == 14) __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));

    serial_puts("\n[EXCEPTION] ");
    if (vec < 32) serial_puts(exc_names[vec]);

    // Print vec, err, rip, cs in hex
    serial_puts("  vec=0x");
    buf[0] = hex[(vec >> 4) & 0xF];
    buf[1] = hex[vec & 0xF];
    buf[2] = '\0';
    serial_puts(buf);

    serial_puts("  err=0x");
    buf[16] = '\0';
    uint64_t v = err;
    for (int i = 15; i >= 0; i--) { buf[i] = hex[v & 0xF]; v >>= 4; }
    serial_puts(buf);

    serial_puts("  rip=0x");
    v = rip;
    for (int i = 15; i >= 0; i--) { buf[i] = hex[v & 0xF]; v >>= 4; }
    serial_puts(buf);

    // CS tells us the ring level: 0x08 = ring 0 (kernel), 0x23 = ring 3 (user)
    serial_puts("  cs=0x");
    buf[0] = hex[(cs >> 4) & 0xF];
    buf[1] = hex[cs & 0xF];
    buf[2] = '\0';
    serial_puts(buf);

    if (vec == 14) {
        serial_puts("  cr2=0x");
        v = cr2;
        for (int i = 15; i >= 0; i--) { buf[i] = hex[v & 0xF]; v >>= 4; }
        serial_puts(buf);
    }

    serial_puts("\n[EXCEPTION] System halted.\n");

    __asm__ volatile ("cli");
    for (;;) __asm__ volatile ("hlt");
}

// ── Gate setup ────────────────────────────────────────────────────────────────

void idt_set_gate(uint8_t vector, void *handler, uint8_t type_attr) {
    uint64_t addr = (uint64_t)handler;
    idt[vector].offset_low  = (uint16_t)(addr & 0xFFFF);
    idt[vector].selector    = KERNEL_CS;
    idt[vector].ist         = 0;
    idt[vector].type_attr   = type_attr;
    idt[vector].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt[vector].offset_high = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt[vector].reserved    = 0;
}

void idt_register_handler(uint8_t vector, irq_handler_t handler) {
    handlers[vector] = handler;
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

void idt_init(void) {
    // Remap PIC: IRQ0-7 → vectors 32-39, IRQ8-15 → 40-47
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, 0xFE);   // mask all IRQs except IRQ0
    outb(0xA1, 0xFF);

    // CPU exceptions 0-31: NASM stubs (no __attribute__((interrupt)))
    for (int i = 0; i < 32; i++) {
        idt_set_gate((uint8_t)i, isr_stubs[i], 0x8E);
        handlers[i] = NULL;
    }
    // IRQ vectors 32-255: use isr_stub_0 as fallback (prints and halts)
    for (int i = 32; i < IDT_ENTRIES; i++) {
        idt_set_gate((uint8_t)i, isr_stub_0, 0x8E);
        handlers[i] = NULL;
    }

    idtr.limit = sizeof(idt) - 1;
    idtr.base  = (uint64_t)&idt;
    __asm__ volatile ("lidt %0" :: "m"(idtr));

    serial_puts("[IDT] Initialized, PIC remapped.\n");
}
