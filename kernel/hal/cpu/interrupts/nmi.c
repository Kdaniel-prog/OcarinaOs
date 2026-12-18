/* kernel/hal/cpu/interrupts/nmi.c — NMI dispatcher (see docs/kernel/logging.md). */
#include "nmi.h"
#include "hal/cpu/smp/smp.h"
#include "core/log/log.h"
#include "lib/text/format.h"

#define NMI_LINE_SIZE 64

void nmi_dispatch(trap_frame_t *frame) {
    if (smp_stop_requested()) smp_stopped_cpu_halt();
    char line[NMI_LINE_SIZE];
    format_text(line, sizeof(line), "[NMI] unknown NMI ignored, rip %016lx", frame->rip);
    log_store_from_nmi(LOG_WARNING, line);
}
