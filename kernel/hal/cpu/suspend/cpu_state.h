/* kernel/hal/cpu/suspend/cpu_state.h — control registers, XCR0, PAT and MTRRs that a CPU loses in S3 or after INIT (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>

#define CPU_STATE_VARIABLE_RANGES 16   /* MTRR pairs kept; more than any current CPU reports */
#define CPU_STATE_FIXED_RANGES    11   /* MSRs of the fixed-range MTRRs (Intel SDM vol. 3 section 12.11.2.2) */

typedef struct {
    uint64_t control_register_0;
    uint64_t control_register_4;
    uint64_t extended_features;              /* IA32_EFER */
    uint64_t extended_control_register_0;    /* XCR0, when CR4.OSXSAVE is set */
    uint64_t page_attribute_table;
    uint64_t memory_type_default;            /* IA32_MTRR_DEF_TYPE */
    uint64_t memory_type_fixed[CPU_STATE_FIXED_RANGES];
    uint64_t memory_type_variable[2 * CPU_STATE_VARIABLE_RANGES];   /* base, mask pairs */
    uint32_t memory_type_variable_count;
    uint8_t  memory_type_fixed_present;
    uint8_t  memory_type_ranges_present;
    uint8_t  page_attribute_table_present;
} cpu_control_state_t;

/* Reads the calling CPU's state. */
void cpu_control_state_save(cpu_control_state_t *state);
/* Writes it to the calling CPU (Linux mtrr_bp_restore and set_mtrr_state, PAT inside the same cache-disabled window); interrupts off. */
void cpu_control_state_restore(const cpu_control_state_t *state);
