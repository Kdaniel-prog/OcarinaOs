#include "idt.h"
#include "serial.h"
#include <stddef.h>

#define IDT_ENTRIES 256
#define KERNEL_CS   0x08  // GDT code segment (Limine sets this up)

static idt_entry_t idt[IDT_ENTRIES];
static idtr_t      idtr;

// ISR stubs declared in isr_stubs.asm
extern void *isr_stubs[IDT_ENTRIES];

// Default handler – catches unhandled interrupts
void isr_default_handler(interrupt_frame_t *frame) {
    serial_puts("[IDT] Unhandled interrupt vector: 0x");
    // print vector
    char buf[3]; buf[2] = '\0';
    uint8_t v = (uint8_t)frame->vector;
    buf[0] = "0123456789abcdef"[v >> 4];
    buf[1] = "0123456789abcdef"[v & 0xF];
    serial_puts(buf);
    serial_puts("\n");
}

// Registered C handlers (index = vector)
static irq_handler_t handlers[IDT_ENTRIES];

// Called from every ISR stub
void isr_common_handler(interrupt_frame_t *frame) {
    if (handlers[frame->vector])
        handlers[frame->vector](frame);
    else
        isr_default_handler(frame);

    // Send EOI to PIC for IRQs (vectors 32–47)
    if (frame->vector >= 32 && frame->vector < 48) {
        if (frame->vector >= 40)
            __asm__ volatile ("outb %0, %1" :: "a"((uint8_t)0x20), "Nd"((uint16_t)0xA0)); // slave EOI
        __asm__ volatile ("outb %0, %1" :: "a"((uint8_t)0x20), "Nd"((uint16_t)0x20));     // master EOI
    }
}

// Register a C handler for a vector
void idt_register_handler(uint8_t vector, irq_handler_t handler) {
    handlers[vector] = handler;
}

static void idt_set_entry(uint8_t vector, void *handler) {
    uint64_t addr = (uint64_t)handler;
    idt[vector].offset_low  = (uint16_t)(addr & 0xFFFF);
    idt[vector].selector    = KERNEL_CS;
    idt[vector].ist         = 0;
    idt[vector].type_attr   = 0x8E; // present, DPL=0, 64-bit interrupt gate
    idt[vector].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt[vector].offset_high = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt[vector].reserved    = 0;
}

void idt_init(void) {
    // Remap PIC: IRQ0-7 → vectors 32-39, IRQ8-15 → 40-47
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x11), "Nd"((uint16_t)0x20)); // init master
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x11), "Nd"((uint16_t)0xA0)); // init slave
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x20), "Nd"((uint16_t)0x21)); // master offset 32
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x28), "Nd"((uint16_t)0xA1)); // slave offset 40
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x04), "Nd"((uint16_t)0x21)); // master: slave at IRQ2
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x02), "Nd"((uint16_t)0xA1)); // slave: cascade id
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x01), "Nd"((uint16_t)0x21)); // 8086 mode
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0x01), "Nd"((uint16_t)0xA1));
    // Mask all IRQs except IRQ0 (timer)
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0xFE), "Nd"((uint16_t)0x21)); // master: only IRQ0 on
    __asm__ volatile (
        "outb %0, %1" :: "a"((uint8_t)0xFF), "Nd"((uint16_t)0xA1)); // slave: all off

    // Set all IDT entries from stubs
    for (int i = 0; i < IDT_ENTRIES; i++) {
        idt_set_entry((uint8_t)i, isr_stubs[i]);
        handlers[i] = NULL;
    }

    idtr.limit = sizeof(idt) - 1;
    idtr.base  = (uint64_t)&idt;
    __asm__ volatile ("lidt %0" :: "m"(idtr));

    serial_puts("[IDT] Initialized, PIC remapped.\n");
}
