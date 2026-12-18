/* kernel/hal/platform/acpi/sleep/acpi_sleep.h — ACPI S3, wake events and the s2idle LPS0 hooks (see docs/drivers/sleep.md). */
#pragma once
#include <stdint.h>

/* The firmware describes S3 (\_S3) on fixed ACPI hardware. */
int  acpi_sleep_memory_supported(void);
/* \_TTS(3) when a suspend to RAM starts and \_TTS(0) when it is over (both optional in AML). */
void acpi_sleep_begin(void);
void acpi_sleep_end(void);
/* Thread context, devices suspended: \_PTS(3), \_SST and the S3 sleep type; 0 or -ENODEV. */
int  acpi_sleep_prepare(void);
/* Interrupts off, APs offline: FACS waking vector, then SLP_EN; returns only if the sleep kept state (0) or failed (-EIO). */
int  acpi_sleep_enter(uint64_t waking_vector);
/* Right after the wake, interrupts still off: S0 sleep type and SCI_EN. */
void acpi_sleep_wake_prepare(void);
/* Thread context after acpi_sleep_prepare: \_SST(2), runtime GPEs, \_WAK, the buttons, \_SST(1), waking vector cleared. */
void acpi_sleep_wake(void);

/* The RTC alarm's fixed event (PM1 RTC_EN): wakes the machine from S3 while enabled. */
void acpi_rtc_wake_initialize(void);
void acpi_rtc_wake_enable(int enable);
/* Sets up the _PRW GPE of every device for wake, enabling buttons, lid, PS/2 keyboard and mouse; before GPE finalization. */
void acpi_wake_devices_initialize(void);

/* s2idle: finds the Low Power S0 Idle device (PNP0D80) and the _DSM functions it implements. */
void acpi_sleep_idle_initialize(void);
/* Linux acpi_s2idle_prepare_late and restore_early: screen off, (Modern Standby) entry; exit, screen on. */
void acpi_sleep_idle_prepare(void);
void acpi_sleep_idle_restore(void);
