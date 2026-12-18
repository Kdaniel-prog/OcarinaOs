/* kernel/hal/cpu/smp/smp.c — bring-up of the application processors; see docs/kernel/scheduler.md. */
#include "smp.h"
#include "hal/cpu/cpu.h"
#include "hal/cpu/interrupts/idt.h"
#include "per_cpu.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/limine/limine_requests.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/cpu/poll.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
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

#define STOP_WAIT_MICROSECONDS 100000   /* how long a stopping CPU gets to answer the NMI */
#define STOP_POLL_MICROSECONDS 100

static volatile uint32_t stop_requested;
static volatile uint32_t stopped_count;

int smp_stop_requested(void) {
    return __atomic_load_n(&stop_requested, __ATOMIC_ACQUIRE);
}

void smp_stopped_cpu_halt(void) {
    __atomic_add_fetch(&stopped_count, 1, __ATOMIC_RELEASE);
    for (;;) __asm__ volatile("cli; hlt");   /* NMIs stay blocked: this handler never returns with IRET */
}

/* The machine is going down: the bounded wait polls the clock, like Linux's smp_send_stop. */
void smp_stop_other_cpus(void) {
    per_cpu_t *self = per_cpu_current();
    uint64_t others = per_cpu_online_mask & ~(1ULL << self->index);
    if (!others || __atomic_exchange_n(&stop_requested, 1, __ATOMIC_ACQ_REL)) return;
    uint32_t target_count = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (!(others & (1ULL << cpu))) continue;
        local_apic_send_nmi(per_cpu_blocks[cpu].local_apic_id);
        target_count++;
    }
    for (uint32_t waited = 0; waited < STOP_WAIT_MICROSECONDS; waited += STOP_POLL_MICROSECONDS) {
        if (__atomic_load_n(&stopped_count, __ATOMIC_ACQUIRE) >= target_count) break;
        system_timer_delay_microseconds(STOP_POLL_MICROSECONDS);
    }
    __atomic_and_fetch(&per_cpu_online_mask, 1ULL << self->index, __ATOMIC_SEQ_CST);
}
