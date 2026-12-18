/* kernel/hal/cpu/cpu.c — per-CPU setup shared by the bootstrap CPU and every application processor (see docs/kernel/scheduler.md). */
#include "cpu.h"
#include "hal/cpu/smp/per_cpu.h"
#include "gdt.h"
#include "hal/cpu/interrupts/idt.h"
#include "msr.h"
#include "cpuid.h"
#include "hal/cpu/interrupts/machine_check.h"
#include "hal/platform/serial.h"

#define EFER_SYSCALL_ENABLE    (1ULL << 0)
#define EFER_NO_EXECUTE_ENABLE (1ULL << 11)
#define CR0_WRITE_PROTECT      (1ULL << 16)   /* ring 0 honours read-only pages */
#define CR4_OSFXSR             (1ULL << 9)    /* FXSAVE/FXRSTOR and SSE in user mode */
#define CR4_OSXMMEXCPT         (1ULL << 10)   /* SSE exceptions raise #XM */
#define CR4_UMIP               (1ULL << 11)   /* SGDT/SIDT/SLDT/SMSW/STR fault in user mode */
#define CR4_SMEP               (1ULL << 20)   /* ring 0 cannot execute user pages */
#define CR4_SMAP               (1ULL << 21)   /* ring 0 cannot touch user pages unless RFLAGS.AC is set */
#define CPUID_STRUCTURED_FEATURES       7
#define CPUID_STRUCTURED_EBX_SMEP       (1U << 7)
#define CPUID_STRUCTURED_EBX_SMAP       (1U << 20)
#define CPUID_STRUCTURED_ECX_UMIP       (1U << 2)
#define CPUID_EXTENDED_FEATURES         0x80000001
#define CPUID_EDX_RDTSCP                (1U << 27)
#define RFLAGS_TRAP            (1ULL << 8)
#define RFLAGS_INTERRUPT       (1ULL << 9)
#define RFLAGS_DIRECTION       (1ULL << 10)
#define RFLAGS_ALIGNMENT_CHECK (1ULL << 18)   /* AC: lets ring 0 bypass SMAP, so SYSCALL clears it */

per_cpu_t per_cpu_blocks[SMP_MAXIMUM_CPUS];
volatile uint64_t per_cpu_online_mask = 1;
uint8_t user_access_smap_enabled;

extern void syscall_entry(void);

/* Swapgs protocol: kernel GS base = this block while in the kernel, user GS base = 0. */
static void per_cpu_install(uint32_t cpu_index) {
    per_cpu_t *cpu = &per_cpu_blocks[cpu_index];
    cpu->self  = cpu;
    cpu->index = cpu_index;
    msr_write(MSR_GS_BASE, (uint64_t)cpu);
    msr_write(MSR_KERNEL_GS_BASE, 0);
}

/* CR4 bits for SMEP, SMAP and UMIP that this CPU supports (CPUID leaf 7). */
static uint64_t cpu_protection_features(void) {
    uint32_t maximum_leaf, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(maximum_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (maximum_leaf < CPUID_STRUCTURED_FEATURES) return 0;
    uint32_t eax;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(CPUID_STRUCTURED_FEATURES), "c"(0));
    return ((ebx & CPUID_STRUCTURED_EBX_SMEP) ? CR4_SMEP : 0) | ((ebx & CPUID_STRUCTURED_EBX_SMAP) ? CR4_SMAP : 0) |
           ((ecx & CPUID_STRUCTURED_ECX_UMIP) ? CR4_UMIP : 0);
}

static void cpu_report_protection(uint64_t features) {
    if (!features) { serial_puts("[CPU] no SMEP, SMAP or UMIP on this CPU\n"); return; }
    serial_puts("[CPU]");
    if (features & CR4_SMEP) serial_puts(" SMEP");
    if (features & CR4_SMAP) serial_puts(" SMAP");
    if (features & CR4_UMIP) serial_puts(" UMIP");
    serial_puts(" on\n");
}

static void cpu_enable_features(uint32_t cpu_index) {
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SYSCALL_ENABLE | EFER_NO_EXECUTE_ENABLE);
    uint64_t protection = cpu_protection_features();
    if (cpu_index == 0) {
        user_access_smap_enabled = (protection & CR4_SMAP) != 0;
        cpu_report_protection(protection);
    }
    uint64_t control_register_4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(control_register_4));
    __asm__ volatile("mov %0, %%cr4" :: "r"(control_register_4 | CR4_OSFXSR | CR4_OSXMMEXCPT | protection));
    uint64_t control_register_0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(control_register_0));
    __asm__ volatile("mov %0, %%cr0" :: "r"(control_register_0 | CR0_WRITE_PROTECT));   /* kernel writes hit copy-on-write too */
}

/* STAR: kernel CS/SS on entry; SYSRET would use user SS = base+8, CS = base+16 (we return with IRETQ). */
static void cpu_syscall_initialize(void) {
    msr_write(MSR_STAR, ((uint64_t)GDT_KERNEL_CS << 32) | ((uint64_t)GDT_KERNEL_SS << 48));
    msr_write(MSR_LSTAR, (uint64_t)syscall_entry);
    msr_write(MSR_FMASK, RFLAGS_TRAP | RFLAGS_INTERRUPT | RFLAGS_DIRECTION | RFLAGS_ALIGNMENT_CHECK);
}

/* RDTSCP returns IA32_TSC_AUX: the CPU number for the vDSO's getcpu (Linux setup_getcpu, node 0). */
static void cpu_processor_number_initialize(uint32_t cpu_index) {
    if (cpuid_maximum_leaf(CPUID_EXTENDED_FEATURES) < CPUID_EXTENDED_FEATURES) return;
    if (cpuid_query(CPUID_EXTENDED_FEATURES, 0).edx & CPUID_EDX_RDTSCP) msr_write(MSR_TSC_AUX, cpu_index);
}

/* Hook for CPU microcode updates (backlog ticket INST-2); there is no microcode loader yet. */
static void cpu_microcode_update(void) { }

static void cpu_tables_load(uint32_t cpu_index) {
    gdt_initialize_cpu(cpu_index);
    idt_load();
    per_cpu_install(cpu_index);
    cpu_syscall_initialize();
    cpu_processor_number_initialize(cpu_index);
    machine_check_initialize();
}

void cpu_initialize_current(uint32_t cpu_index) {
    cpu_microcode_update();
    cpu_enable_features(cpu_index);
    cpu_tables_load(cpu_index);
}

void cpu_resume_current(uint32_t cpu_index) {
    cpu_microcode_update();
    cpu_tables_load(cpu_index);
}
