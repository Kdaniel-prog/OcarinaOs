/* hal/cpu/cpu.c — per-CPU setup shared by the bootstrap CPU and every application processor (see docs/scheduler.md). */
#include "cpu.h"
#include "per_cpu.h"
#include "gdt.h"
#include "idt.h"
#include "msr.h"

#define EFER_SYSCALL_ENABLE    (1ULL << 0)
#define EFER_NO_EXECUTE_ENABLE (1ULL << 11)
#define CR0_WRITE_PROTECT      (1ULL << 16)   /* ring 0 honours read-only pages */
#define CR4_OSFXSR             (1ULL << 9)    /* FXSAVE/FXRSTOR and SSE in user mode */
#define CR4_OSXMMEXCPT         (1ULL << 10)   /* SSE exceptions raise #XM */
#define RFLAGS_TRAP            (1ULL << 8)
#define RFLAGS_INTERRUPT       (1ULL << 9)
#define RFLAGS_DIRECTION       (1ULL << 10)

per_cpu_t per_cpu_blocks[SMP_MAXIMUM_CPUS];
volatile uint64_t per_cpu_online_mask = 1;

extern void syscall_entry(void);

/* Swapgs protocol: kernel GS base = this block while in the kernel, user GS base = 0. */
static void per_cpu_install(uint32_t cpu_index) {
    per_cpu_t *cpu = &per_cpu_blocks[cpu_index];
    cpu->self  = cpu;
    cpu->index = cpu_index;
    msr_write(MSR_GS_BASE, (uint64_t)cpu);
    msr_write(MSR_KERNEL_GS_BASE, 0);
}

static void cpu_enable_features(void) {
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SYSCALL_ENABLE | EFER_NO_EXECUTE_ENABLE);
    uint64_t control_register_4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(control_register_4));
    __asm__ volatile("mov %0, %%cr4" :: "r"(control_register_4 | CR4_OSFXSR | CR4_OSXMMEXCPT));
    uint64_t control_register_0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(control_register_0));
    __asm__ volatile("mov %0, %%cr0" :: "r"(control_register_0 | CR0_WRITE_PROTECT));   /* kernel writes hit copy-on-write too */
}

/* STAR: kernel CS/SS on entry; SYSRET would use user SS = base+8, CS = base+16 (we return with IRETQ). */
static void cpu_syscall_initialize(void) {
    msr_write(MSR_STAR, ((uint64_t)GDT_KERNEL_CS << 32) | ((uint64_t)GDT_KERNEL_SS << 48));
    msr_write(MSR_LSTAR, (uint64_t)syscall_entry);
    msr_write(MSR_FMASK, RFLAGS_TRAP | RFLAGS_INTERRUPT | RFLAGS_DIRECTION);
}

/* Hook for CPU microcode updates (backlog ticket INST-2); there is no microcode loader yet. */
static void cpu_microcode_update(void) { }

/* Hook for machine-check banks (backlog ticket REL-3); MCA reporting is not set up yet. */
static void cpu_machine_check_initialize(void) { }

void cpu_initialize_current(uint32_t cpu_index) {
    cpu_microcode_update();
    cpu_enable_features();
    gdt_initialize_cpu(cpu_index);
    idt_load();
    per_cpu_install(cpu_index);
    cpu_syscall_initialize();
    cpu_machine_check_initialize();
}
