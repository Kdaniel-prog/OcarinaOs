/* kernel/core/panic/panic.h — fatal errors: kernel panics with registers and a call trace, killing faulting user threads (docs/kernel/logging.md). */
#pragma once
#include <stdint.h>
#include "hal/cpu/trap_frame.h"

/* The one panic path: stops every CPU, prints the reason, task, control registers and call trace, saves the log to pstore, then halts or reboots (panic=N); see docs/kernel/logging.md and docs/kernel/crash-capture.md. */
void kernel_panic(const char *format, ...) __attribute__((noreturn, format(printf, 1, 2)));
/* Same for an unhandled CPU exception, with the full trap frame; fault_address is CR2 for page faults. */
void kernel_panic_exception(const trap_frame_t *frame, uint64_t fault_address) __attribute__((noreturn));

/* A ring-3 fault no personality handled: log it and end the process, the rest of the system keeps running. */
void user_fault_terminate(const trap_frame_t *frame, uint64_t fault_address) __attribute__((noreturn));
/* "sysrq-trigger": 'c' dereferences NULL in the kernel, like Linux's crash test (docs/kernel/logging.md). */
void sysrq_handle(char key);

/* Short name of a CPU exception vector, for example "#PF Page Fault". */
const char *exception_name(uint64_t vector);
