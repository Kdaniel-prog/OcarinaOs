/* kernel/hal/cpu/interrupts/machine_check.c — Machine Check Architecture setup and register access (see docs/kernel/logging.md#machine-check). */
#include "machine_check.h"
#include "hal/cpu/msr.h"
#include "hal/cpu/smp/per_cpu.h"
#include "core/log/log.h"

#define MSR_MCG_CAP            0x179
#define MSR_MCG_STATUS         0x17A
#define MSR_MCG_CONTROL        0x17B
#define MSR_BANK_BASE          0x400   /* per bank: control, status, address, misc */
#define BANK_REGISTER_COUNT    4
#define MCG_CAP_BANK_MASK      0xFF
#define MCG_CAP_CONTROL_PRESENT (1ULL << 8)
#define CPUID_FEATURES         1
#define CPUID_EDX_MCE          (1U << 7)
#define CPUID_EDX_MCA          (1U << 14)
#define CR4_MCE                (1ULL << 6)
#define ALL_BITS               0xFFFFFFFFFFFFFFFFULL

static uint32_t bank_register(uint32_t bank, uint32_t index) { return MSR_BANK_BASE + bank * BANK_REGISTER_COUNT + index; }

static int machine_check_supported(void) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(CPUID_FEATURES), "c"(0));
    return (edx & CPUID_EDX_MCE) && (edx & CPUID_EDX_MCA);
}

uint32_t machine_check_bank_count(void) {
    return machine_check_supported() ? (uint32_t)(msr_read(MSR_MCG_CAP) & MCG_CAP_BANK_MASK) : 0;
}

uint64_t machine_check_global_status(void) { return msr_read(MSR_MCG_STATUS); }

void machine_check_bank_read(uint32_t bank, uint64_t *status, uint64_t *address, uint64_t *misc) {
    *status  = msr_read(bank_register(bank, 1));
    *address = msr_read(bank_register(bank, 2));
    *misc    = msr_read(bank_register(bank, 3));
}

static void stale_error_report(uint32_t bank) {
    uint64_t status, address, misc;
    machine_check_bank_read(bank, &status, &address, &misc);
    if (status & MACHINE_CHECK_STATUS_VALID)
        log_write(LOG_WARNING, "[MCE] CPU %u bank %u: earlier error, status %016lx address %016lx misc %016lx",
                  per_cpu_current()->index, bank, status, address, misc);
    msr_write(bank_register(bank, 1), 0);
}

void machine_check_initialize(void) {
    uint32_t banks = machine_check_bank_count();
    if (!banks) return;
    if (msr_read(MSR_MCG_CAP) & MCG_CAP_CONTROL_PRESENT) msr_write(MSR_MCG_CONTROL, ALL_BITS);
    for (uint32_t bank = 0; bank < banks; bank++) {
        msr_write(bank_register(bank, 0), ALL_BITS);
        stale_error_report(bank);
    }
    uint64_t control_register;
    __asm__ volatile("mov %%cr4, %0" : "=r"(control_register));
    __asm__ volatile("mov %0, %%cr4" :: "r"(control_register | CR4_MCE));
    if (per_cpu_current()->index == 0) log_write(LOG_INFO, "[MCE] %u banks, machine-check exception on", banks);
}
