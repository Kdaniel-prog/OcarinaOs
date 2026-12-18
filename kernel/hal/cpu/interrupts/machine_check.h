/* kernel/hal/cpu/interrupts/machine_check.h — Machine Check Architecture setup and the #MC report (see docs/kernel/logging.md#machine-check). */
#pragma once
#include <stdint.h>

#define MACHINE_CHECK_STATUS_VALID 0x8000000000000000ULL

/* Per CPU: enables every MCA bank and CR4.MCE, logs and clears the errors an earlier boot or the firmware left. */
void machine_check_initialize(void);
/* Number of error-reporting banks of the executing CPU (0 without MCA). */
uint32_t machine_check_bank_count(void);
/* MCG_STATUS of the executing CPU. */
uint64_t machine_check_global_status(void);
/* The registers of one bank; no locks and no logging, for the panic report. */
void machine_check_bank_read(uint32_t bank, uint64_t *status, uint64_t *address, uint64_t *misc);
