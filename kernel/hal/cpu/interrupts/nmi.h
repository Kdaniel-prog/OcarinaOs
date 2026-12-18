/* kernel/hal/cpu/interrupts/nmi.h — NMI dispatcher (see docs/kernel/logging.md). */
#pragma once
#include "hal/cpu/trap_frame.h"

/* Called from nmi_entry in irq.asm with GS already pointing at this CPU's block. */
void nmi_dispatch(trap_frame_t *frame);
