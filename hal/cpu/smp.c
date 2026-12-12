/* hal/cpu/smp.c — bring-up of the application processors; see docs/drivers/platform.md. */
#include "smp.h"
#include "gdt.h"
#include "idt.h"
#include "msr.h"
#include "per_cpu.h"
#include "local_apic.h"
#include "spinlock.h"
#include "platform/limine_requests.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define APPLICATION_PROCESSOR_STACK_PAGES 4
#define PAGE_SIZE                         4096
#define EFER_NO_EXECUTE_ENABLE            (1ULL << 11)
#define STARTUP_TIMEOUT_TICKS             SYSTEM_TIMER_FREQUENCY_HZ

typedef struct {
    uint64_t   stack_top;   /* first field: read by smp_entry.asm */
    uint32_t   cpu_index;
    per_cpu_t *per_cpu;
} application_processor_start_t;

extern void smp_application_processor_entry(struct limine_smp_info *info);

static application_processor_start_t start_blocks[SMP_MAXIMUM_CPUS];
static volatile uint32_t online_cpu_count = 1;

void smp_application_processor_main(application_processor_start_t *start);

/* No interrupt is routed to an application processor yet, so it sleeps until threads can run on it. */
void smp_application_processor_main(application_processor_start_t *start) {
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_NO_EXECUTE_ENABLE);
    vmm_switch_pagemap(kernel_pagemap);
    gdt_initialize_cpu(start->cpu_index);
    idt_load();
    msr_write(MSR_GS_BASE, (uint64_t)start->per_cpu);
    msr_write(MSR_KERNEL_GS_BASE, 0);
    local_apic_initialize_application_processor();
    __atomic_fetch_add(&online_cpu_count, 1, __ATOMIC_SEQ_CST);
    for (;;) __asm__ volatile("sti; hlt");
}

static int smp_prepare_start_block(uint32_t cpu_index) {
    void *stack_physical = pmm_alloc_contiguous(APPLICATION_PROCESSOR_STACK_PAGES);
    per_cpu_t *per_cpu = kmalloc(sizeof(per_cpu_t));
    if (!stack_physical || !per_cpu) return 0;
    *per_cpu = (per_cpu_t){0};
    start_blocks[cpu_index].stack_top = (uint64_t)phys_to_virt((uint64_t)stack_physical) + APPLICATION_PROCESSOR_STACK_PAGES * PAGE_SIZE;
    start_blocks[cpu_index].cpu_index = cpu_index;
    start_blocks[cpu_index].per_cpu = per_cpu;
    return 1;
}

static void smp_wait_for_application_processors(uint32_t expected_cpu_count) {
    uint64_t flags = interrupts_save_and_disable();
    uint64_t deadline = tick_count + STARTUP_TIMEOUT_TICKS;
    while (__atomic_load_n(&online_cpu_count, __ATOMIC_SEQ_CST) < expected_cpu_count && tick_count < deadline)
        __asm__ volatile("sti; hlt; cli");
    interrupts_restore(flags);
}

void smp_initialize(void) {
    struct limine_smp_response *response = limine_smp_request.response;
    if (!response) {
        serial_puts("[SMP] no MP response from the bootloader, 1 CPU online\n");
        return;
    }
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
    serial_put_decimal(online_cpu_count);
    serial_puts(" CPUs online, application processors idle in hlt\n");
}
