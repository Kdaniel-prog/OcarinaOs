/* kernel/hal/cpu/power/cpu_idle.h — CPU idle states (HLT, MWAIT, ACPI I/O C-states) and the idle governor (see docs/kernel/scheduler.md, "Idle states"). */
#pragma once
#include <stdint.h>

#define CPU_IDLE_STATE_MAXIMUM     8
#define CPU_IDLE_NAME_LENGTH       8
#define CPU_IDLE_DESCRIPTION_LENGTH 32

typedef enum {
    CPU_IDLE_ENTRY_HALT,
    CPU_IDLE_ENTRY_MWAIT,
    CPU_IDLE_ENTRY_IO_PORT,
} cpu_idle_entry_t;

typedef struct {
    char     name[CPU_IDLE_NAME_LENGTH];               // "C1", "C2", ... as Linux names ACPI states
    char     description[CPU_IDLE_DESCRIPTION_LENGTH]; // "ACPI HLT", "ACPI FFH MWAIT 0x20", "ACPI IOPORT 0x414"
    uint8_t  entry;                                    // cpu_idle_entry_t
    uint8_t  acpi_type;                                // 1, 2 or 3
    uint32_t address;                                  // MWAIT hint or I/O port
    uint32_t exit_latency_microseconds;
} cpu_idle_state_t;

/* MONITOR/MWAIT and its interrupt break-event extension (CPUID leaf 5). */
int  cpu_idle_mwait_supported(void);
/* Picks the states from ACPI _CST (HLT alone without one); after the AML interpreter, before sysfs. */
void cpu_idle_initialize(void);
/* /sys/devices/system/cpu/cpuN/cpuidle/stateK with name, desc, latency, residency, usage and time. */
void cpu_idle_sysfs_initialize(void);
/* The idle loop, interrupts off: enters the deepest state that pays off before next_event (0 = none); returns with interrupts off. */
void cpu_idle_enter(uint64_t next_event);
