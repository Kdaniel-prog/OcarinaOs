/* kernel/compatibility/linux/system/umip.h — Linux-compatible emulation of SGDT, SIDT and SMSW under UMIP (arch/x86/kernel/umip.c). */
#pragma once
#include "hal/cpu/trap_frame.h"

/* For a user-mode #GP: emulates the instruction at frame->rip and returns 1, or returns 0 (the caller sends SIGSEGV). */
int umip_emulate(trap_frame_t *frame);
