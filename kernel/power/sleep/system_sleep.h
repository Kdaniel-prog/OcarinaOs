/* kernel/power/sleep/system_sleep.h — suspend to idle (s2idle) and suspend to RAM (S3), Linux kernel/power/suspend.c order (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>

typedef enum {
    SYSTEM_SLEEP_NONE,
    SYSTEM_SLEEP_IDLE,     /* "freeze": devices suspended, CPUs in their deepest idle state */
    SYSTEM_SLEEP_MEMORY,   /* "mem" with mem_sleep "deep": ACPI S3 */
} system_sleep_state_t;

/* Linux pm_test levels (kernel/power/main.c) in their order: each one stops the transition at that point and goes back. */
typedef enum {
    SYSTEM_SLEEP_TEST_NONE, SYSTEM_SLEEP_TEST_CORE, SYSTEM_SLEEP_TEST_PROCESSORS, SYSTEM_SLEEP_TEST_PLATFORM,
    SYSTEM_SLEEP_TEST_DEVICES, SYSTEM_SLEEP_TEST_FREEZER, SYSTEM_SLEEP_TEST_COUNT,
} system_sleep_test_t;

/* S3 is described by the firmware (ACPI \_S3 on fixed hardware). */
int system_sleep_memory_available(void);
/* Linux task context: freeze, suspend, sleep until a wake event, resume (stops at the test level); 0 or -errno. */
int system_sleep_enter(system_sleep_state_t state, system_sleep_test_t test);
/* The state being entered while a transition runs, SYSTEM_SLEEP_NONE otherwise: drivers keep wake sources armed for s2idle. */
system_sleep_state_t system_sleep_target(void);
/* Any context: an input, button or alarm event ends s2idle (Linux pm_wakeup_event); during a suspend to RAM it aborts the sleep. */
void system_sleep_wakeup_event(void);
/* /sys/power/state, mem_sleep and pm_test (sleep_sysfs.c). */
void system_sleep_sysfs_initialize(void);
