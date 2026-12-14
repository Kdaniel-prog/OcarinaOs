/* hal/cpu/nmi.c — NMI dispatcher (see docs/logging.md). */
#include "nmi.h"
#include "core/panic.h"
#include "core/log.h"
#include "lib/format.h"

#define NMI_LINE_SIZE 64

void nmi_dispatch(trap_frame_t *frame) {
    if (panic_in_progress()) panic_stop_this_cpu();
    char line[NMI_LINE_SIZE];
    format_text(line, sizeof(line), "[NMI] unknown NMI ignored, rip %016lx", frame->rip);
    log_store_from_nmi(LOG_WARNING, line);
}
