#include <stdint.h>
#include <stddef.h>
#include "../../hal/serial.h"
#include "../../hal/limine_requests.h"
#include "../../hal/idt.h"
#include "../../hal/pit.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"

volatile uint64_t tick_count = 0;

extern void irq0_handler(void);

void kmain(void) {
    serial_init();
    serial_puts("[OcarinaOs] Kernel booted.\n");

    // Physical memory manager
    if (limine_memmap_request.response == NULL) {
        serial_puts("[PMM] FATAL: No memory map from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    pmm_init(limine_memmap_request.response);
    serial_puts("[PMM] Physical memory manager initialized.\n");

    // Virtual memory manager
    if (limine_hhdm_request.response == NULL) {
        serial_puts("[VMM] FATAL: No HHDM from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    vmm_init(limine_hhdm_request.response->offset);

    // Interrupt descriptor table + timer IRQ
    idt_init();
    idt_set_gate(32, irq0_handler, 0x8E);

    // PIT ~100 Hz
    pit_init(100);

    // Scheduler
    sched_init();

    serial_puts("[OcarinaOs] All subsystems initialized.\n");
    serial_puts("[OcarinaOs] Ready for personality layer (Phase 3).\n");

    __asm__ volatile ("sti");
    for (;;) __asm__ volatile ("hlt");
}
