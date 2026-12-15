/* kernel/hal/cpu/nmi.h — NMI dispatcher (see docs/logging.md). */
#pragma once
#include "trap_frame.h"

/* Called from nmi_entry in irq.asm with GS already pointing at this CPU's block. */
void nmi_dispatch(trap_frame_t *frame);
