/* kernel/hal/platform/acpi/interpreter/acpi_interpreter.h — the uACPI AML interpreter: namespace, events, embedded controller, _PRT routing (see docs/drivers/platform.md). */
#pragma once
#include "hal/platform/io_apic.h"
#include "hal/bus/pci.h"
#include "hal/cpu/power/cpu_idle.h"

typedef struct acpi_work {
    struct acpi_work *next;
    void            (*handler)(void *context);
    void             *context;
} acpi_work_t;

/* Loads the DSDT and SSDTs, starts the embedded controller, selects the IOAPIC model (\_PIC(1)), runs _STA/_INI; after pci_initialize(). */
void acpi_interpreter_initialize(void);
/* Buttons, lid, batteries, AC and GPEs: needs /dev/input and /sys (after devfs_init); enables the GPEs that have AML handlers. */
void acpi_events_initialize(void);
/* The lid as Linux's acpi_lid_open reports it: 1 open, 0 closed, -ENODEV without a lid device. */
int  acpi_lid_state(void);
/* Batteries and AC adapters in /sys/class/power_supply, kept current by Notify and a re-read while discharging. */
void acpi_power_supply_initialize(void);
/* Outputs with _BCL and _BCM: /sys/class/backlight and the brightness keys. */
void acpi_video_initialize(void);
/* A Linux GPU driver registered its panel backlight: /sys/class/backlight/acpi_video* go away, as in Linux. */
void acpi_video_native_backlight_registered(void);
/* Fills line with the IOAPIC input of the device's INTx pin from the _PRT tables; returns 0 when ACPI does not describe it. */
int  acpi_pci_interrupt_line(const pci_device_t *device, io_apic_line_t *line);

/* The namespace node of a PCI function (its ACPI companion, found by _ADR below its bus), NULL when the firmware has none. */
void *acpi_pci_device_node(const pci_device_t *device);

/* Between the interpreter files: set once the namespace is initialized. */
int  acpi_interpreter_ready(void);
/* Interrupt-safe: queues work for the ACPI thread on the bootstrap CPU; the item must not be queued already. */
void acpi_work_schedule(acpi_work_t *work);
/* Finds the ECDT or PNP0C09 controller and installs its address space and GPE handlers; before namespace initialization. */
void acpi_embedded_controller_initialize(void);
/* Runs _PTS(5) and reads \_S5 through the interpreter; 0 when S5 cannot be entered. Thread context, before other CPUs stop. */
int  acpi_power_off_prepare(void);
/* Enters S5 after acpi_power_off_prepare; returns only on failure. */
void acpi_power_off(void);
/* Writes the FADT reset register (I/O, memory or PCI configuration space); returns when there is none or it failed. */
void acpi_reset(void);
/* Declares the OS capabilities (_OSC, else _PDC) on every processor, then reads _CST of the first one; returns the state count. */
int  acpi_processor_idle_states(cpu_idle_state_t *states, int capacity);
