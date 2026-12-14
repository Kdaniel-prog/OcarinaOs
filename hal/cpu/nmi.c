/* hal/cpu/nmi.c — NMI dispatcher (see docs/logging.md). */
#include "nmi.h"
#include "smp.h"
#include "platform/serial.h"

void nmi_dispatch(trap_frame_t *frame) {
    if (smp_stop_requested()) smp_stopped_cpu_halt();
    serial_puts("[NMI] unknown NMI ignored, rip ");
    serial_put_hex(frame->rip, 16);
    serial_puts("\n");
}
