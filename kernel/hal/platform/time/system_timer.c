/* kernel/hal/platform/time/system_timer.c — clock source, calibration and per-CPU one-shot timer events; see docs/kernel/scheduler.md. */
#include "hal/cpu/cpuid.h"
#include "core/boot_parameters.h"
#include "system_timer.h"
#include "pit.h"
#include "hpet.h"
#include "rtc.h"
#include "hal/platform/io_apic.h"
#include "hal/platform/serial.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/cpu/spinlock.h"
#include "hal/cpu/port_io.h"
#include <stddef.h>

#define PIT_IRQ                       0
#define CALIBRATION_FREQUENCY_HZ      100
#define CALIBRATION_PIT_TICKS         10        /* 100 ms */
#define NANOSECONDS_PER_SECOND        1000000000ULL
#define FEMTOSECONDS_PER_NANOSECOND   1000000ULL
#define HERTZ_PER_MEGAHERTZ           1000000ULL
#define FIXED_POINT_SHIFT             32
#define LOCAL_APIC_MAXIMUM_COUNTS     0xFFFFFFFFULL
#define CPUID_FEATURES                0x1
#define CPUID_POWER_MANAGEMENT        0x6
#define CPUID_EXTENDED_BASE           0x80000000
#define CPUID_EXTENDED_POWER          0x80000007
#define CPUID_ECX_TSC_DEADLINE        (1u << 24)
#define CPUID_EAX_ALWAYS_RUNNING_APIC_TIMER (1u << 2)
#define CPUID_EDX_INVARIANT_TSC       (1u << 8)
#define DIAGNOSTIC_PORT               0x80      /* a write stalls the bus for about one microsecond */
#define NANOSECONDS_PER_MICROSECOND   1000ULL

volatile uint64_t tick_count = 0;

typedef enum { CLOCK_SOURCE_TSC, CLOCK_SOURCE_HPET } clock_source_t;

static clock_source_t clock_source;
static int      tsc_deadline_available;
static uint64_t counter_at_base;                 /* TSC or HPET value at nanoseconds_at_base */
static uint64_t tsc_at_base;
static uint64_t nanoseconds_at_base;
static uint64_t counter_to_nanoseconds;          /* 32.32 fixed point */
static uint64_t tsc_to_nanoseconds;              /* 32.32 fixed point, for the CPU clock */
static uint64_t nanoseconds_to_tsc;              /* 32.32 fixed point, for TSC-deadline mode */
static uint64_t nanoseconds_to_local_apic_counts; /* 32.32 fixed point, for count mode */
static volatile uint64_t clock_floor;            /* largest time handed out, survives a counter reset */
static int64_t  realtime_offset;
static volatile uint64_t calibration_pit_ticks;
static int64_t  rtc_seconds_at_suspend;
static uint64_t suspended_nanoseconds;          /* time spent in S3, which CLOCK_BOOTTIME counts and CLOCK_MONOTONIC does not */

static inline uint64_t read_tsc(void) {
    uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static uint64_t fixed_point_multiply(uint64_t value, uint64_t factor) {
    return (uint64_t)(((unsigned __int128)value * factor) >> FIXED_POINT_SHIFT);
}

/* base + value * factor, saturated: a far deadline ("sleep infinity") must not wrap into the past. */
static uint64_t fixed_point_add_saturated(uint64_t base, uint64_t value, uint64_t factor) {
    unsigned __int128 sum = (((unsigned __int128)value * factor) >> FIXED_POINT_SHIFT) + base;
    return sum > UINT64_MAX ? UINT64_MAX : (uint64_t)sum;
}

static uint64_t read_clock_counter(void) {
    return clock_source == CLOCK_SOURCE_TSC ? read_tsc() : hpet_read_counter();
}

uint64_t system_timer_nanoseconds(void) {
    return nanoseconds_at_base + fixed_point_multiply(read_clock_counter() - counter_at_base, counter_to_nanoseconds);
}

uint64_t system_timer_cpu_clock(void) {
    return nanoseconds_at_base + fixed_point_multiply(read_tsc() - tsc_at_base, tsc_to_nanoseconds);
}

int system_timer_tsc_parameters(system_timer_tsc_t *parameters) {
    if (clock_source != CLOCK_SOURCE_TSC || !counter_to_nanoseconds) return 0;
    *parameters = (system_timer_tsc_t){ .tsc_at_base = counter_at_base, .nanoseconds_at_base = nanoseconds_at_base,
                                        .tsc_to_nanoseconds = counter_to_nanoseconds };
    return 1;
}

int system_timer_ready(void) {
    return counter_to_nanoseconds != 0;
}

int64_t system_timer_realtime_offset(void) {
    return realtime_offset;
}

uint64_t system_timer_suspended_nanoseconds(void) { return suspended_nanoseconds; }

void system_timer_set_realtime_offset(int64_t offset) {
    realtime_offset = offset;
}

void system_timer_update_ticks(uint64_t now) {
    uint64_t floor = clock_floor;
    while (now > floor && !__atomic_compare_exchange_n(&clock_floor, &floor, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    uint64_t ticks = now / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
    uint64_t current = tick_count;
    while (ticks > current && !__atomic_compare_exchange_n(&tick_count, &current, ticks, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

void system_timer_resynchronize(void) {
    nanoseconds_at_base = clock_floor;
    tsc_at_base = read_tsc();
    counter_at_base = clock_source == CLOCK_SOURCE_TSC ? tsc_at_base : hpet_read_counter();
}

void system_timer_suspend(void) {
    system_timer_update_ticks(system_timer_nanoseconds());
    rtc_seconds_at_suspend = rtc_read_unix_seconds();
}

/* Linux timekeeping_resume: the counters restarted, monotonic time goes on where it stopped, the wall clock by the time asleep. */
void system_timer_resume(void) {
    hpet_resume();
    system_timer_resynchronize();
    int64_t seconds_asleep = rtc_read_unix_seconds() - rtc_seconds_at_suspend;
    if (seconds_asleep > 0) {
        realtime_offset += seconds_asleep * (int64_t)NANOSECONDS_PER_SECOND;
        suspended_nanoseconds += (uint64_t)seconds_asleep * NANOSECONDS_PER_SECOND;
    }
    local_apic_timer_set_one_shot(IDT_VECTOR_LOCAL_APIC_TIMER, tsc_deadline_available);
}

void system_timer_set_event(uint64_t deadline) {
    if (tsc_deadline_available) {
        local_apic_timer_arm_tsc_deadline(deadline ? fixed_point_add_saturated(tsc_at_base, deadline - nanoseconds_at_base, nanoseconds_to_tsc) : 0);
        return;
    }
    if (!deadline) { local_apic_timer_arm_counts(0); return; }
    uint64_t now = system_timer_nanoseconds();
    uint64_t counts = deadline > now ? fixed_point_multiply(deadline - now, nanoseconds_to_local_apic_counts) : 1;
    if (counts == 0) counts = 1;
    if (counts > LOCAL_APIC_MAXIMUM_COUNTS) counts = LOCAL_APIC_MAXIMUM_COUNTS;   /* the handler re-arms the rest */
    local_apic_timer_arm_counts((uint32_t)counts);
}

void system_timer_delay_microseconds(uint32_t microseconds) {
    if (!counter_to_nanoseconds) {
        while (microseconds--) port_write8(DIAGNOSTIC_PORT, 0);
        return;
    }
    uint64_t deadline = system_timer_nanoseconds() + microseconds * NANOSECONDS_PER_MICROSECOND;
    while (system_timer_nanoseconds() < deadline) __asm__ volatile("pause");
}

void system_timer_initialize_application_processor(void) {
    local_apic_timer_set_one_shot(IDT_VECTOR_LOCAL_APIC_TIMER, tsc_deadline_available);
}

// ── Calibration ───────────────────────────────────────────────────────────────

static void calibration_pit_interrupt(void *context) {
    (void)context;
    calibration_pit_ticks++;
}

/* Interrupts are off around the hlt, so the tick cannot arrive between the check and the hlt. */
static void wait_for_pit_tick(void) {
    uint64_t start = calibration_pit_ticks;
    while (calibration_pit_ticks == start) __asm__ volatile("sti; hlt; cli");
}

typedef struct {
    uint64_t tsc_delta;
    uint64_t hpet_delta;
    uint64_t local_apic_counts;
    uint64_t elapsed_nanoseconds;
} calibration_t;

/* Reads every counter at two PIT edges; with an HPET the interrupt latency at the edges does not matter. */
static calibration_t calibrate(int hpet_available) {
    calibration_t result;
    uint8_t pit_vector = IDT_VECTOR_LEGACY_IRQ_BASE + PIT_IRQ;
    idt_register_handler(pit_vector, calibration_pit_interrupt, NULL);
    pit_initialize(CALIBRATION_FREQUENCY_HZ);
    io_apic_route_legacy_irq(PIT_IRQ, pit_vector);
    uint64_t flags = interrupts_save_and_disable();
    wait_for_pit_tick();
    local_apic_timer_start_counting();
    uint64_t start_tsc = read_tsc();
    uint64_t start_hpet = hpet_available ? hpet_read_counter() : 0;
    for (int tick = 0; tick < CALIBRATION_PIT_TICKS; tick++) wait_for_pit_tick();
    result.local_apic_counts = local_apic_timer_elapsed_counts();
    result.tsc_delta = read_tsc() - start_tsc;
    result.hpet_delta = hpet_available ? hpet_read_counter() - start_hpet : 0;
    interrupts_restore(flags);
    io_apic_mask_legacy_irq(PIT_IRQ);
    idt_register_handler(pit_vector, NULL, NULL);
    result.elapsed_nanoseconds = hpet_available
        ? result.hpet_delta * hpet_period_femtoseconds() / FEMTOSECONDS_PER_NANOSECOND
        : CALIBRATION_PIT_TICKS * pit_period_nanoseconds();
    return result;
}

static void report_timer_setup(const calibration_t *calibration, int invariant_tsc, int always_running_apic_timer) {
    serial_puts("[TIMER] TSC ");
    serial_put_decimal(calibration->tsc_delta * NANOSECONDS_PER_SECOND / calibration->elapsed_nanoseconds / HERTZ_PER_MEGAHERTZ);
    serial_puts(invariant_tsc ? " MHz invariant" : " MHz not invariant");
    serial_puts(", clock source ");
    serial_puts(clock_source == CLOCK_SOURCE_TSC ? "TSC" : "HPET");
    serial_puts(", one-shot LAPIC timer in ");
    serial_puts(tsc_deadline_available ? "TSC-deadline mode" : "count mode");
    serial_puts(always_running_apic_timer ? ", ARAT\n" : ", no ARAT (deep C-states would need an HPET broadcast)\n");
    serial_puts("[TIMER] tickless: no periodic tick on idle CPUs\n");
}

void system_timer_initialize(void) {
    int tsc_deadline_supported = (cpuid_query(CPUID_FEATURES, 0).ecx & CPUID_ECX_TSC_DEADLINE) != 0;
    int always_running_apic_timer = cpuid_maximum_leaf(0) >= CPUID_POWER_MANAGEMENT &&
                                    (cpuid_query(CPUID_POWER_MANAGEMENT, 0).eax & CPUID_EAX_ALWAYS_RUNNING_APIC_TIMER);
    int invariant_tsc = cpuid_maximum_leaf(CPUID_EXTENDED_BASE) >= CPUID_EXTENDED_POWER &&
                        (cpuid_query(CPUID_EXTENDED_POWER, 0).edx & CPUID_EDX_INVARIANT_TSC);
    int hpet_available = hpet_initialize();
    calibration_t calibration = calibrate(hpet_available);

    int tsc_reliable = invariant_tsc || boot_parameters_has("tsc", "reliable");   /* Linux tsc=reliable: a VM's steady TSC */
    clock_source = (tsc_reliable || !hpet_available) ? CLOCK_SOURCE_TSC : CLOCK_SOURCE_HPET;
    uint64_t counter_delta = clock_source == CLOCK_SOURCE_TSC ? calibration.tsc_delta : calibration.hpet_delta;
    counter_to_nanoseconds = (calibration.elapsed_nanoseconds << FIXED_POINT_SHIFT) / counter_delta;
    nanoseconds_to_tsc = (calibration.tsc_delta << FIXED_POINT_SHIFT) / calibration.elapsed_nanoseconds;
    tsc_to_nanoseconds = (calibration.elapsed_nanoseconds << FIXED_POINT_SHIFT) / calibration.tsc_delta;
    nanoseconds_to_local_apic_counts = (calibration.local_apic_counts << FIXED_POINT_SHIFT) / calibration.elapsed_nanoseconds;
    tsc_deadline_available = tsc_deadline_supported && invariant_tsc;
    system_timer_resynchronize();
    realtime_offset = rtc_read_unix_seconds() * (int64_t)NANOSECONDS_PER_SECOND - (int64_t)system_timer_nanoseconds();
    local_apic_timer_set_one_shot(IDT_VECTOR_LOCAL_APIC_TIMER, tsc_deadline_available);
    report_timer_setup(&calibration, invariant_tsc, always_running_apic_timer);
}
