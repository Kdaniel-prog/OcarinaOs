/* kernel/hal/cpu/interrupts/exception_table.h — fault fixups for the user-memory helpers in user_copy.asm (see docs/kernel/kernel-hardening.md). */
#pragma once
#include "hal/cpu/trap_frame.h"

/* Sorts the table once at boot so lookups are a binary search. */
void exception_table_initialize(void);
/* If a kernel-mode fault hit a marked instruction, points frame->rip at its fixup and returns 1. */
int  exception_table_fixup(trap_frame_t *frame);
