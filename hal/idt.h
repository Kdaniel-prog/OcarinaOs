#pragma once
#include <stdint.h>

// IDT entry (16 bytes)
typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;        // Interrupt Stack Table index (0 = none)
    uint8_t  type_attr;  // type + DPL + present
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} idt_entry_t;

// IDTR register
typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} idtr_t;

// CPU register state pushed by ISR stubs
typedef struct __attribute__((packed)) {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx;
    uint64_t vector;     // interrupt vector
    uint64_t error;      // error code (or 0)
    uint64_t rip, cs, rflags, rsp, ss;
} interrupt_frame_t;

typedef void (*irq_handler_t)(interrupt_frame_t *);

void idt_init(void);
void idt_register_handler(uint8_t vector, irq_handler_t handler);
