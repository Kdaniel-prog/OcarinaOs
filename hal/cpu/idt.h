#pragma once
#include <stdint.h>

// Minimal interrupt frame pushed by CPU (no error code)
typedef struct __attribute__((packed)) {
    uint64_t rip, cs, rflags, rsp, ss;
} interrupt_frame_t;

// Interrupt frame for exceptions that push an error code
typedef struct __attribute__((packed)) {
    uint64_t error;
    uint64_t rip, cs, rflags, rsp, ss;
} interrupt_frame_err_t;

typedef void (*irq_handler_t)(interrupt_frame_t *);

void idt_init(void);
void idt_set_gate(uint8_t vector, void *handler, uint8_t type_attr);
void idt_register_handler(uint8_t vector, irq_handler_t handler);
