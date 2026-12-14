/* hal/cpu/smp.c — bring-up of the application processors; see docs/scheduler.md. */
#include "smp.h"
#include "cpu.h"
#include "idt.h"
#include "per_cpu.h"
#include "local_apic.h"
#include "spinlock.h"
#include "platform/limine_requests.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include "cpu/poll.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define APPLICATION_PROCESSOR_STACK_PAGES 4
#define PAGE_SIZE                         4096
#define STARTUP_TIMEOUT_NANOSECONDS       1000000000ULL

typedef struct {
    uint64_t stack_top;   /* first field: read by smp_entry.asm */
    uint32_t cpu_index;
} application_processor_start_t;

extern void smp_application_processor_entry(struct limine_smp_info *info);

static application_processor_start_t start_blocks[SMP_MAXIMUM_CPUS];
static void (*application_processor_idle)(void);

void smp_application_processor_main(application_processor_start_t *start);

/* The same per-CPU setup as the bootstrap CPU, then a reschedule IPI tells the waiting bootstrap CPU it is up. */
void smp_application_processor_main(application_processor_start_t *start) {
    vmm_switch_pagemap(kernel_pagemap);
    cpu_initialize_current(start->cpu_index);
    local_apic_initialize_application_processor();
    system_timer_initialize_application_processor();
    __atomic_or_fetch(&per_cpu_online_mask, 1ULL << start->cpu_index, __ATOMIC_SEQ_CST);
    local_apic_send_ipi(local_apic_bootstrap_id(), IDT_VECTOR_RESCHEDULE);
    application_processor_idle();
}

static int smp_prepare_start_block(uint32_t cpu_index) {
    void *stack_physical = pmm_alloc_contiguous(APPLICATION_PROCESSOR_STACK_PAGES);
    if (!stack_physical) return 0;
    start_blocks[cpu_index].stack_top = (uint64_t)phys_to_virt((uint64_t)stack_physical) + APPLICATION_PROCESSOR_STACK_PAGES * PAGE_SIZE;
    start_blocks[cpu_index].cpu_index = cpu_index;
    return 1;
}

static uint32_t online_cpu_count(void) {
    uint64_t mask = per_cpu_online_mask;
    uint32_t count = 0;
    for (; mask; mask &= mask - 1) count++;
    return count;
}

/* Sleeps in hlt; each application processor's IPI or the timeout timer wakes it. */
static void smp_wait_for_application_processors(uint32_t expected_cpu_count) {
    uint64_t deadline = system_timer_nanoseconds() + STARTUP_TIMEOUT_NANOSECONDS;
    uint64_t flags = interrupts_save_and_disable();
    while (online_cpu_count() < expected_cpu_count && system_timer_nanoseconds() < deadline) {
        system_timer_set_event(deadline);
        __asm__ volatile("sti; hlt; cli");
    }
    system_timer_set_event(0);
    interrupts_restore(flags);
}

void smp_initialize(void (*idle)(void)) {
    struct limine_smp_response *response = limine_smp_request.response;
    if (!response) {
        serial_puts("[SMP] no MP response from the bootloader, 1 CPU online\n");
        return;
    }
    application_processor_idle = idle;
    uint32_t next_cpu_index = 1;
    for (uint64_t index = 0; index < response->cpu_count && next_cpu_index < SMP_MAXIMUM_CPUS; index++) {
        struct limine_smp_info *info = response->cpus[index];
        if (info->lapic_id == response->bsp_lapic_id) continue;
        if (!smp_prepare_start_block(next_cpu_index)) break;
        info->extra_argument = (uint64_t)&start_blocks[next_cpu_index];
        __atomic_store_n(&info->goto_address, smp_application_processor_entry, __ATOMIC_SEQ_CST);
        next_cpu_index++;
    }
    smp_wait_for_application_processors(next_cpu_index);
    serial_puts("[SMP] ");
    serial_put_decimal(online_cpu_count());
    serial_puts(" CPUs online, threads run on all of them\n");
}

#define STOP_TIMEOUT_MILLISECONDS 1000   /* Linux native_stop_other_cpus waits one second */

/* Leaving the online mask keeps TLB shootdowns from waiting for a halted CPU. */
static void stop_this_cpu(void *context) {
    (void)context;
    __atomic_and_fetch(&per_cpu_online_mask, ~(1ULL << per_cpu_current()->index), __ATOMIC_SEQ_CST);
    for (;;) __asm__ volatile("cli; hlt");
}

void smp_stop_other_cpus(void) {
    uint64_t self = 1ULL << per_cpu_current()->index;
    if (per_cpu_online_mask == self) return;
    int vector = idt_allocate_vector(stop_this_cpu, NULL);
    if (vector < 0) return;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++)
        if ((per_cpu_online_mask & ~self) & (1ULL << cpu)) local_apic_send_ipi(per_cpu_blocks[cpu].local_apic_id, (uint8_t)vector);
    if (!SLEEP_UNTIL(per_cpu_online_mask == self, STOP_TIMEOUT_MILLISECONDS)) serial_puts("[SMP] some CPUs did not stop\n");
}
