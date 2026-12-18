#pragma once
#include "hal/cpu/trap_frame.h"

/* Registers the NT personality's process release hook (it closes the handle table). */
void nt_syscall_init(void);
/* Runs the NT service numbered by RAX and returns its NTSTATUS in RAX (STATUS_INVALID_SYSTEM_SERVICE when unknown). */
void nt_dispatch(trap_frame_t *frame);
