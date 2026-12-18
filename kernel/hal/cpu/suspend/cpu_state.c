/* kernel/hal/cpu/suspend/cpu_state.c — saves and restores the CPU state that S3 and INIT reset (see docs/drivers/sleep.md). */
#include "cpu_state.h"
#include "hal/cpu/cpuid.h"
#include "hal/cpu/msr.h"

#define CPUID_FEATURES                1
#define CPUID_EDX_MEMORY_TYPE_RANGES  (1u << 12)
#define CPUID_EDX_PAGE_ATTRIBUTE_TABLE (1u << 16)
#define MSR_MEMORY_TYPE_CAPABILITIES  0xFE
#define MSR_MEMORY_TYPE_DEFAULT       0x2FF
#define MSR_MEMORY_TYPE_VARIABLE_BASE 0x200
#define MSR_PAGE_ATTRIBUTE_TABLE      0x277
#define MEMORY_TYPE_VARIABLE_COUNT    0xFFu
#define MEMORY_TYPE_FIXED_SUPPORTED   (1u << 8)
#define MEMORY_TYPE_ENABLE            (1ULL << 11)
#define CR0_NOT_WRITE_THROUGH         (1ULL << 29)
#define CR0_CACHE_DISABLE             (1ULL << 30)
#define CR4_PAGE_GLOBAL_ENABLE        (1ULL << 7)
#define CR4_OS_EXTENDED_SAVE          (1ULL << 18)

/* IA32_MTRR_FIX64K_00000, FIX16K_80000/A0000 and FIX4K_C0000 to F8000, in that order. */
static const uint32_t fixed_range_registers[CPU_STATE_FIXED_RANGES] = {
    0x250, 0x258, 0x259, 0x268, 0x269, 0x26A, 0x26B, 0x26C, 0x26D, 0x26E, 0x26F,
};

static uint64_t control_register_0_read(void) { uint64_t value; __asm__ volatile("mov %%cr0, %0" : "=r"(value)); return value; }
static uint64_t control_register_4_read(void) { uint64_t value; __asm__ volatile("mov %%cr4, %0" : "=r"(value)); return value; }
static void control_register_0_write(uint64_t value) { __asm__ volatile("mov %0, %%cr0" :: "r"(value) : "memory"); }
static void control_register_4_write(uint64_t value) { __asm__ volatile("mov %0, %%cr4" :: "r"(value) : "memory"); }
static void cache_write_back_invalidate(void) { __asm__ volatile("wbinvd" ::: "memory"); }

static void translation_buffer_flush(void) {
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
}

static uint64_t extended_control_register_read(void) {
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return ((uint64_t)high << 32) | low;
}

static void extended_control_register_write(uint64_t value) {
    __asm__ volatile("xsetbv" :: "c"(0), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

static void memory_types_save(cpu_control_state_t *state, uint32_t features) {
    state->page_attribute_table_present = (features & CPUID_EDX_PAGE_ATTRIBUTE_TABLE) != 0;
    if (state->page_attribute_table_present) state->page_attribute_table = msr_read(MSR_PAGE_ATTRIBUTE_TABLE);
    state->memory_type_ranges_present = (features & CPUID_EDX_MEMORY_TYPE_RANGES) != 0;
    if (!state->memory_type_ranges_present) return;
    uint64_t capabilities = msr_read(MSR_MEMORY_TYPE_CAPABILITIES);
    uint32_t count = (uint32_t)(capabilities & MEMORY_TYPE_VARIABLE_COUNT);
    state->memory_type_variable_count = count < CPU_STATE_VARIABLE_RANGES ? count : CPU_STATE_VARIABLE_RANGES;
    state->memory_type_fixed_present = (capabilities & MEMORY_TYPE_FIXED_SUPPORTED) != 0;
    state->memory_type_default = msr_read(MSR_MEMORY_TYPE_DEFAULT);
    for (uint32_t index = 0; state->memory_type_fixed_present && index < CPU_STATE_FIXED_RANGES; index++)
        state->memory_type_fixed[index] = msr_read(fixed_range_registers[index]);
    for (uint32_t index = 0; index < 2 * state->memory_type_variable_count; index++)
        state->memory_type_variable[index] = msr_read(MSR_MEMORY_TYPE_VARIABLE_BASE + index);
}

void cpu_control_state_save(cpu_control_state_t *state) {
    state->control_register_0 = control_register_0_read();
    state->control_register_4 = control_register_4_read();
    state->extended_features = msr_read(MSR_EFER);
    if (state->control_register_4 & CR4_OS_EXTENDED_SAVE) state->extended_control_register_0 = extended_control_register_read();
    memory_types_save(state, cpuid_query(CPUID_FEATURES, 0).edx);
}

static void memory_types_write(const cpu_control_state_t *state) {
    if (state->memory_type_ranges_present) {
        msr_write(MSR_MEMORY_TYPE_DEFAULT, state->memory_type_default & ~MEMORY_TYPE_ENABLE);
        for (uint32_t index = 0; state->memory_type_fixed_present && index < CPU_STATE_FIXED_RANGES; index++)
            msr_write(fixed_range_registers[index], state->memory_type_fixed[index]);
        for (uint32_t index = 0; index < 2 * state->memory_type_variable_count; index++)
            msr_write(MSR_MEMORY_TYPE_VARIABLE_BASE + index, state->memory_type_variable[index]);
    }
    if (state->page_attribute_table_present) msr_write(MSR_PAGE_ATTRIBUTE_TABLE, state->page_attribute_table);
    if (state->memory_type_ranges_present) msr_write(MSR_MEMORY_TYPE_DEFAULT, state->memory_type_default);
}

/* Intel SDM vol. 3 section 12.11.7.2: caches off and flushed, global pages off, then the memory-type registers. */
static void memory_types_restore(const cpu_control_state_t *state) {
    uint64_t control_register_0 = control_register_0_read();
    control_register_0_write((control_register_0 | CR0_CACHE_DISABLE) & ~CR0_NOT_WRITE_THROUGH);
    cache_write_back_invalidate();
    uint64_t control_register_4 = control_register_4_read();
    if (control_register_4 & CR4_PAGE_GLOBAL_ENABLE) control_register_4_write(control_register_4 & ~CR4_PAGE_GLOBAL_ENABLE);
    else translation_buffer_flush();
    memory_types_write(state);
    cache_write_back_invalidate();
    translation_buffer_flush();
    control_register_0_write(control_register_0);
    control_register_4_write(control_register_4);
}

void cpu_control_state_restore(const cpu_control_state_t *state) {
    control_register_4_write(state->control_register_4);
    if (state->control_register_4 & CR4_OS_EXTENDED_SAVE) extended_control_register_write(state->extended_control_register_0);
    msr_write(MSR_EFER, state->extended_features);
    control_register_0_write(state->control_register_0);
    memory_types_restore(state);
}
