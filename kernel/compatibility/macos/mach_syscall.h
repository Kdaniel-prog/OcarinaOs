#pragma once
#include "hal/cpu/trap_frame.h"

/* Runs a BSD call (positive RAX: result in RAX, carry flag on error) or a Mach trap (negative RAX: kern_return_t). */
void mach_dispatch(trap_frame_t *frame);
