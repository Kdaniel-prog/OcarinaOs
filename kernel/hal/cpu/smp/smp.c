/* kernel/hal/cpu/smp/smp.c — bring-up of the application processors; see docs/kernel/scheduler.md. */
#include "smp.h"
#include "hal/cpu/cpu.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/suspend/cpu_state.h"
#include "real_mode_trampoline.h"
#include "tlb.h"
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
#define STARTUP_TIMEOUT_TICKS             SYSTEM_TIMER_TICKS_PER_SECOND
#define INIT_DELAY_TICKS                  2        /* at least the 10 ms the MP specification asks for after INIT */
#define STARTUP_RETRY_MICROSECONDS        200      /* before the second STARTUP IPI, as Linux waits */
#define ENOMEM                            12
#define EIO                               5

typedef struct {
    uint64_t stack_top;   /* first field: read by smp_entry.asm */
    uint32_t cpu_index;
    const cpu_control_state_t *control_state;   /* the bootstrap CPU's, for a restart; NULL when Limine started it */
} application_processor_start_t;

extern void smp_application_processor_entry(struct limine_smp_info *info);
extern void smp_application_processor_restart(application_processor_start_t *start);
static wait_queue_t cpu_state_waiters = WAIT_QUEUE_INITIALIZER;   /* a CPU came online or went offline */

static application_processor_start_t start_blocks[SMP_MAXIMUM_CPUS];
static void (*application_processor_idle)(void);

void smp_application_processor_main(application_processor_start_t *start);

/* The same per-CPU setup as the bootstrap CPU, then a reschedule IPI tells the waiting bootstrap CPU it is up. */
void smp_application_processor_main(application_processor_start_t *start) {
    vmm_switch_pagemap(kernel_pagemap);
    if (start->control_state) cpu_control_state_restore(start->control_state);
    cpu_initialize_current(start->cpu_index);
    local_apic_initialize_application_processor();
    system_timer_initialize_application_processor();
    __atomic_or_fetch(&per_cpu_online_mask, 1ULL << start->cpu_index, __ATOMIC_SEQ_CST);
    local_apic_send_ipi(local_apic_bootstrap_id(), IDT_VECTOR_RESCHEDULE);
    wait_queue_wake_all(&cpu_state_waiters);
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

/* ── CPU offline and online (docs/scheduler.md) ─────────────────────────── */

void smp_offline_current_cpu(void) {
    system_timer_set_event(0);
    tlb_leave_current_cpu();
    wait_queue_wake_all(&cpu_state_waiters);
    for (;;) __asm__ volatile("cli; hlt");   /* only INIT (smp_cpu_online) gets it out */
}

static int cpu_online(void *context) {
    return (per_cpu_online_mask & (1ULL << (uint32_t)(uintptr_t)context)) != 0;
}

static int cpu_offline(void *context) { return !cpu_online(context); }

int smp_wait_for_cpu_offline(uint32_t cpu, uint64_t deadline_tick) {
    return wait_queue_wait_timeout(&cpu_state_waiters, cpu_offline, (void *)(uintptr_t)cpu, deadline_tick);
}

/* INIT, then STARTUP twice (Intel MP specification B.4); the second one is ignored once the CPU runs. */
static void start_through_trampoline(uint32_t local_apic_id, uint64_t trampoline_page) {
    local_apic_send_init(local_apic_id);
    sched_sleep_until(tick_count + INIT_DELAY_TICKS);
    local_apic_send_startup(local_apic_id, trampoline_page);
    system_timer_delay_microseconds(STARTUP_RETRY_MICROSECONDS);
    local_apic_send_startup(local_apic_id, trampoline_page);
}

int smp_cpu_online(uint32_t cpu, const cpu_control_state_t *control_state) {
    application_processor_start_t *start = &start_blocks[cpu];
    if (cpu == 0 || cpu >= SMP_MAXIMUM_CPUS || !start->stack_top) return -EIO;
    if (cpu_online((void *)(uintptr_t)cpu)) return 0;
    start->control_state = control_state;
    real_mode_trampoline_target_t target = {
        .entry = (uint64_t)smp_application_processor_restart, .stack_top = start->stack_top, .argument = (uint64_t)start,
    };
    uint64_t trampoline_page = real_mode_trampoline_prepare(&target);
    if (!trampoline_page) return -ENOMEM;
    start_through_trampoline(per_cpu_blocks[cpu].local_apic_id, trampoline_page);
    void *context = (void *)(uintptr_t)cpu;
    return wait_queue_wait_timeout(&cpu_state_waiters, cpu_online, context, tick_count + STARTUP_TIMEOUT_TICKS) ? 0 : -EIO;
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
