/* kernel/hal/cpu/interrupts/idt.h — IDT setup and device interrupt vectors (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>
#include "hal/cpu/trap_frame.h"

#define IDT_VECTOR_LEGACY_IRQ_BASE   32    /* ISA IRQ n arrives on vector 32 + n */
#define IDT_VECTOR_DYNAMIC_FIRST     48    /* MSI/MSI-X vectors come from 48-239 */
#define IDT_VECTOR_DYNAMIC_LAST      0xEF
#define IDT_VECTOR_LOCAL_APIC_TIMER  0xF0
#define IDT_VECTOR_RESCHEDULE        0xF1  /* IPI with no handler: the return from the interrupt reschedules */
#define IDT_VECTOR_TLB_SHOOTDOWN     0xF2
#define IDT_VECTOR_SPURIOUS          0xFF

/* Runs in interrupt context with interrupts disabled; the LAPIC EOI is sent after it returns. */
typedef void (*interrupt_handler_t)(void *context);

void idt_initialize(void);
void idt_load(void);
void idt_register_handler(uint8_t vector, interrupt_handler_t handler, void *context);
/* Reserve a free vector from the dynamic range and install the handler; returns -1 when none is left. */
int  idt_allocate_vector(interrupt_handler_t handler, void *context);

/* Called first for every CPU exception; returns 1 if it resolved the exception and execution may resume. */
typedef int (*exception_hook_t)(trap_frame_t *frame, uint64_t fault_address);
void idt_set_exception_hook(exception_hook_t hook);
