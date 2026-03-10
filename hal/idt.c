#include "idt.h"
#include "serial.h"
#include <stddef.h>

#define IDT_ENTRIES 256
#define KERNEL_CS   0x08

// IDT entry (16 bytes)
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

// Default handler – GCC generates correct iretq epilogue
__attribute__((interrupt))
static void idt_default_handler(interrupt_frame_t *frame) {
    (void)frame;
    serial_puts("[IDT] Unhandled interrupt.\n");
}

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

void idt_init(void) {
    // Remap PIC: IRQ0-7 → vectors 32-39, IRQ8-15 → 40-47
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    // Mask all IRQs except IRQ0 (timer)
    outb(0x21, 0xFE);
    outb(0xA1, 0xFF);

    // Fill all entries with the default handler
    for (int i = 0; i < IDT_ENTRIES; i++) {
        idt_set_gate((uint8_t)i, idt_default_handler, 0x8E);
        handlers[i] = NULL;
    }

    idtr.limit = sizeof(idt) - 1;
    idtr.base  = (uint64_t)&idt;
    __asm__ volatile ("lidt %0" :: "m"(idtr));

    serial_puts("[IDT] Initialized, PIC remapped.\n");
}
