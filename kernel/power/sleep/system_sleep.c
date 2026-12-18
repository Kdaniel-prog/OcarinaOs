/* kernel/power/sleep/system_sleep.c — s2idle and S3 in Linux's suspend_devices_and_enter order (see docs/drivers/sleep.md). */
#include "system_sleep.h"
#include "thread_freezer.h"
#include "block/block.h"
#include "hal/bus/pci.h"
#include "core/log/log.h"
#include "hal/cpu/suspend/cpu_state.h"
#include "hal/cpu/suspend/cpu_suspend.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/cpu/smp/real_mode_trampoline.h"
#include "hal/cpu/smp/smp.h"
#include "device/device.h"
#include "drivers/gpu/bga/bga.h"
#include "drivers/input/ps2/mouse.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "compatibility/linux/process/task.h"
#include "hal/platform/acpi/sleep/acpi_sleep.h"
#include "hal/platform/cpu_power/cpu_frequency.h"
#include "hal/platform/io_apic.h"
#include "hal/platform/time/rtc.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "sched/sched.h"
#include "vfs/vfs.h"
#include <stddef.h>

#define EBUSY                 16
#define ENOMEM                12
#define EAGAIN                11
#define BOOTSTRAP_CPU         0
#define FREEZER_TIMEOUT_TICKS (5 * SYSTEM_TIMER_TICKS_PER_SECOND)

static system_sleep_state_t sleep_target;
static system_sleep_test_t  sleep_test;
static uint32_t             wakeup_pending;
static wait_queue_t         wakeup_waiters = WAIT_QUEUE_INITIALIZER;
static cpu_control_state_t  processor_state;   /* what the application processors load when they come back */

int system_sleep_memory_available(void) { return acpi_sleep_memory_supported(); }

system_sleep_state_t system_sleep_target(void) { return __atomic_load_n(&sleep_target, __ATOMIC_ACQUIRE); }

void system_sleep_wakeup_event(void) {
    if (system_sleep_target() == SYSTEM_SLEEP_NONE) return;
    __atomic_store_n(&wakeup_pending, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&wakeup_waiters);
}

static int wakeup_arrived(void *context) {
    (void)context;
    return __atomic_load_n(&wakeup_pending, __ATOMIC_ACQUIRE) != 0;
}

/* Linux s2idle_loop: every CPU idles in hlt until an input, button or alarm event. */
static int idle_platform_stage(void) {
    acpi_sleep_idle_prepare();
    if (sleep_test == SYSTEM_SLEEP_TEST_NONE) {
        log_write(LOG_INFO, "[sleep] entering s2idle");
        wait_queue_wait(&wakeup_waiters, wakeup_arrived, NULL);
        log_write(LOG_INFO, "[sleep] resumed from s2idle");
    }
    acpi_sleep_idle_restore();
    return 0;
}

/* After the firmware ran the waking vector: the chipset, ACPI and the local APIC first. */
static int machine_sleep(void) {
    pci_chipset_suspend();
    bga_suspend();
    int result = cpu_suspend(acpi_sleep_enter);
    if (result) return result;
    pci_chipset_resume();
    acpi_sleep_wake_prepare();
    local_apic_resume();
    return 0;
}

/* Linux syscore_resume: the legacy devices lost their settings; after the IOAPIC, so no edge-triggered interrupt they raise is lost. */
static void legacy_devices_resume(void) {
    serial_resume();
    ps2_controller_resume();
    rtc_resume();
    bga_resume();
}

/* Interrupts off from here until the wake: Linux syscore_suspend, then the sleep itself. */
static int core_stage(void) {
    if (!io_apic_suspend()) return -ENOMEM;
    uint64_t flags = interrupts_save_and_disable();
    system_timer_suspend();
    int result = 0, slept = 0;
    if (wakeup_arrived(NULL)) result = -EBUSY;
    else if (sleep_test == SYSTEM_SLEEP_TEST_NONE) slept = !(result = machine_sleep());
    system_timer_resume();
    io_apic_resume();
    if (slept) legacy_devices_resume();
    interrupts_restore(flags);
    return result;
}

/* Linux pm_sleep_disable_secondary_cpus and enable: the bootstrap CPU sleeps alone. */
static int processors_stage(void) {
    uint64_t offline_cpus = 0;
    int result = 0;
    cpu_control_state_save(&processor_state);
    uint64_t others = sched_online_cpu_mask() & ~(1ULL << BOOTSTRAP_CPU);
    for (uint32_t cpu = 0; others >> cpu && !result; cpu++) {
        if (!(others & (1ULL << cpu))) continue;
        result = sched_cpu_offline(cpu);
        if (!result) offline_cpus |= 1ULL << cpu;
    }
    if (!result && sleep_test != SYSTEM_SLEEP_TEST_PROCESSORS) result = core_stage();
    for (uint32_t cpu = 0; offline_cpus >> cpu; cpu++)
        if ((offline_cpus & (1ULL << cpu)) && smp_cpu_online(cpu, &processor_state))
            log_write(LOG_WARNING, "[sleep] CPU %u did not come back online", cpu);
    real_mode_trampoline_release();
    cpu_frequency_resume();
    return result;
}

static int memory_platform_stage(void) {
    int result = acpi_sleep_prepare();
    if (result) return result;
    if (sleep_test == SYSTEM_SLEEP_TEST_NONE) log_write(LOG_INFO, "[sleep] entering S3");
    if (sleep_test != SYSTEM_SLEEP_TEST_PLATFORM) result = processors_stage();
    linux_time_resume();
    acpi_sleep_wake();
    if (sleep_test == SYSTEM_SLEEP_TEST_NONE) log_write(LOG_INFO, result ? "[sleep] S3 aborted" : "[sleep] resumed from S3");
    return result;
}

/* device_power_transition calls it once every device is suspended. */
static int platform_stage(void) {
    if (sleep_test == SYSTEM_SLEEP_TEST_DEVICES) return 0;
    return system_sleep_target() == SYSTEM_SLEEP_IDLE ? idle_platform_stage() : memory_platform_stage();
}

/* Linux order: sync while kernel threads still run, then they park, so none drives a device while it sleeps. */
static int devices_stage(void) {
    vfs_sync_all();
    int result = kernel_threads_freeze(tick_count + FREEZER_TIMEOUT_TICKS);
    if (result) return result;
    block_io_suspend();
    result = device_power_transition(platform_stage);
    block_io_resume();
    kernel_threads_thaw();
    return result;
}

/* Freeze at the return-to-user barrier before touching storage or devices; thaw even when the resume failed. */
static int freeze_stage(void) {
    int result = cgroup_power_freeze(tick_count + FREEZER_TIMEOUT_TICKS);
    if (result) return result;
    if (sleep_test != SYSTEM_SLEEP_TEST_FREEZER) result = devices_stage();
    cgroup_power_thaw();
    return result;
}

/* The S3 path runs on the bootstrap CPU: the others go offline. */
static int run_on_bootstrap_cpu(void) {
    thread_t *self = sched_current();
    uint64_t affinity = self->affinity_mask;
    if (sched_set_affinity(self, 1ULL << BOOTSTRAP_CPU)) return -EBUSY;
    sched_yield();
    int result = sched_current_cpu() == BOOTSTRAP_CPU ? freeze_stage() : -EBUSY;
    sched_set_affinity(self, affinity);
    return result;
}

int system_sleep_enter(system_sleep_state_t state, system_sleep_test_t test) {
    if (state == SYSTEM_SLEEP_IDLE && test != SYSTEM_SLEEP_TEST_NONE && test <= SYSTEM_SLEEP_TEST_PROCESSORS) return -EAGAIN;
    __atomic_store_n(&wakeup_pending, 0, __ATOMIC_RELEASE);
    sleep_test = test;
    __atomic_store_n(&sleep_target, state, __ATOMIC_RELEASE);
    int result;
    if (state == SYSTEM_SLEEP_IDLE) {
        result = freeze_stage();
    } else {
        acpi_sleep_begin();
        result = run_on_bootstrap_cpu();
        acpi_sleep_end();
    }
    __atomic_store_n(&sleep_target, SYSTEM_SLEEP_NONE, __ATOMIC_RELEASE);
    return result;
}
