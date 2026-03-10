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

// Demo threads – run 3 times then exit
static void thread_a(void) {
    for (int i = 0; i < 3; i++) {
        serial_puts("[Thread A] Linux personality placeholder\n");
        sched_yield();
    }
    thread_exit();
}

static void thread_b(void) {
    for (int i = 0; i < 3; i++) {
        serial_puts("[Thread B] Windows personality placeholder\n");
        sched_yield();
    }
    thread_exit();
}

static volatile uint64_t tick_count = 0;

// Timer IRQ handler – just counts ticks, no context switch from ISR
static void timer_handler(interrupt_frame_t *frame) {
    (void)frame;
    tick_count++;
}

void kmain(void) {
    serial_init();
    serial_puts("[OcarinaOs] Kernel booted.\n");

    // PMM
    if (limine_memmap_request.response == NULL) {
        serial_puts("[PMM] FATAL: No memory map from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    pmm_init(limine_memmap_request.response);
    serial_puts("[PMM] Physical memory manager initialized.\n");

    // VMM
    if (limine_hhdm_request.response == NULL) {
        serial_puts("[VMM] FATAL: No HHDM from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    vmm_init(limine_hhdm_request.response->offset);

    // IDT
    idt_init();
    idt_register_handler(32, timer_handler); // IRQ0 → vector 32

    // PIT (~100 Hz)
    pit_init(100);

    // Scheduler
    sched_init();

    // Create two demo kernel threads (Linux/Windows placeholders)
    process_t *proc_a = process_create(PERSONALITY_LINUX);
    thread_t  *ta     = thread_create(proc_a, thread_a);
    sched_add_thread(ta);

    process_t *proc_b = process_create(PERSONALITY_WINDOWS);
    thread_t  *tb     = thread_create(proc_b, thread_b);
    sched_add_thread(tb);

    // TEST 1: cooperative scheduling WITHOUT interrupts
    serial_puts("[OcarinaOs] Testing cooperative scheduler (no interrupts).\n");
    for (int i = 0; i < 6; i++) {
        sched_yield();
    }
    serial_puts("[OcarinaOs] Cooperative test done.\n");

    // TEST 2: enable interrupts – if this crashes, IDT is broken
    serial_puts("[OcarinaOs] Enabling interrupts.\n");
    __asm__ volatile ("sti");
    for (;;) __asm__ volatile ("hlt");
}
