/* hal/cpu/nmi.c — NMI dispatcher (see docs/logging.md). */
#include "nmi.h"
#include "core/panic.h"
#include "platform/serial.h"

void nmi_dispatch(trap_frame_t *frame) {
    if (panic_in_progress()) panic_stop_this_cpu();
    serial_puts("[NMI] unknown NMI ignored, rip ");
    serial_put_hex(frame->rip, 16);
    serial_puts("\n");
}
