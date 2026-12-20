# Platform: ACPI, APIC, MSI, SMP, wait queues (phase H1)

This page explains how OcarinaOs finds the hardware platform, routes interrupts and starts the other CPUs.
It also covers how drivers get interrupts and how they block. The code lives in `kernel/hal/platform/` (ACPI, IOAPIC, system
timer), `kernel/hal/cpu/` (LAPIC, IDT, SMP, spinlocks), `kernel/hal/bus/pci.c` (ECAM, MSI) and `kernel/sched/sched.c` (wait queues, idle).
Scheduling on all CPUs, the kernel lock, tickless timers and the lock order are in [../scheduler.md](../kernel/scheduler.md).

## Boot order (`kmain`)
1. `idt_initialize()`: exception gates 0-31 and one stub per device vector 32-255. `cpu_initialize_current(0)`: GDT,
   TSS, IDT, GS base, EFER, CR4 and the syscall MSRs of the bootstrap CPU (the APs run the same function).
2. `acpi_initialize()`: needs `vmm_init`; the RSDP and every table are mapped with `vmm_map_firmware_memory`, because
   Limine base revision 3 leaves ACPI memory out of the HHDM. Boot stops if there is no MADT, because interrupts can't be routed.
3. `local_apic_initialize_bootstrap()`, `io_apic_initialize()`: the 8259 PIC is remapped to 0x20-0x2F and fully masked.
4. `system_timer_initialize()`: the PIT calibrates the TSC, HPET and LAPIC timer, then is masked; the LAPIC timer
   runs one-shot (no periodic tick). `tlb_initialize()`, `sched_init()`.
5. `smp_initialize(sched_idle)`: starts the application processors (APs), which enter the scheduler.
6. `pci_initialize()` picks ECAM or port I/O. `acpi_interpreter_initialize()` loads the AML namespace (below), so the
   `_PRT` tables are ready before any driver asks for an INTx line. Drivers then register their interrupts.
7. After the disks are mounted, `cpu_frequency_initialize()`, its self-test and `thermal_initialize()` run
   ([below](#cpu-frequency-and-thermal)): they need the namespace, every CPU online and `/sys`.
8. `kmain` ends in `sched_idle()`.

## ACPI (`kernel/hal/platform/acpi/acpi.c`)
The RSDP comes from the Limine RSDP request. The parser uses the XSDT when the RSDP revision is 2 or higher, otherwise
the RSDT, and it checks every checksum. `acpi_platform()` returns what it found:
- **MADT**: LAPIC address (with the 64-bit override entry), enabled CPUs (xAPIC and x2APIC entries), IOAPICs, and
  interrupt source overrides (ISA IRQ → GSI, polarity, trigger).
- **MCFG**: ECAM regions. **HPET**: base address; `kernel/hal/platform/time/hpet.c` runs its main counter, the clock source when
  the TSC is not invariant.

The FADT (power management registers, reset register, button flags) is read by uACPI, not by this parser.

### AML interpreter (uACPI, `kernel/hal/platform/acpi/interpreter/acpi_interpreter.c`)
[uACPI](https://github.com/uACPI/uACPI) 7.0.0 (MIT) is vendored unchanged in `third_party/uacpi/` and built with the
kernel flags (`UACPI_SOURCES` in the Makefile; `make analyze` skips it). `acpi_interpreter.c` implements its host
functions on kernel primitives:
- Memory: `uacpi_kernel_map` calls `vmm_map_firmware_region`, which maps the missing HHDM pages writable and NX
  (uncached outside RAM, so operation regions on device registers work). Unmap does nothing: the pages stay at their
  HHDM address, so no address space leaks. Allocation is `kmalloc`/`kfree`.
- PCI configuration space through `pci_configuration_read/write8/16/32` (segment 0), I/O ports with `in`/`out`.
- Mutexes and events: a semaphore is a unit counter plus a `wait_queue_t`; taking a unit is the wait condition, so it
  runs under the queue lock and can't miss a signal. Spinlocks are `spinlock_t` with interrupts saved.
- The SCI handler goes on a vector from `idt_allocate_vector`, level-triggered and active-low unless the MADT overrides
  it. GPE methods, Notify handlers and button presses are queued (`acpi_work_schedule`, a spinlock FIFO) and run in
  the ACPI work thread, pinned to the bootstrap CPU as uACPI asks for GPE methods (SMI firmware bugs). AML may sleep
  or wait for the embedded controller there without holding up the kernel services thread.
- Sleep and stall use the scheduler's timed sleep and the system timer delay.
- `_OSI`: uACPI answers every Windows version up to "Windows 2022", like Windows 11; the feature strings Linux enables
  ("Module Device", "Processor Device", "3.0 _SCP Extensions", "Processor Aggregator Device") are turned on too.

Boot order: `uacpi_initialize`, the work thread, `uacpi_namespace_load` (also installs the SCI and the GPE blocks), the
embedded controller, `uacpi_set_interrupt_model(IOAPIC)` (runs `\_PIC(1)`), then `uacpi_namespace_initialize`
(`_STA`, `_INI`, `_REG`). After devfs, `acpi_events_initialize()` adds the buttons and calls
`uacpi_finalize_gpe_initialization`, which enables every GPE with an `_Lxx`/`_Exx` method (QEMU: 2). QEMU loads 260
objects on q35 and 349 on `pc`. Nothing polls, so the interpreter costs no CPU while idle. If it fails, the kernel logs
`[ACPI] AML interpreter unavailable (...), PCI INTx uses the firmware interrupt lines` and keeps going.

### Buttons and lid (`kernel/hal/platform/acpi/acpi_events.c`)
Like Linux `drivers/acpi/button.c`, each button is an evdev device (`BUS_HOST`, product 1 for power, 3 for sleep)
that reports `KEY_POWER` or `KEY_SLEEP` press and release. A fixed button (the FADT `PWR_BUTTON`/`SLP_BUTTON` flag is
clear) comes through a uACPI fixed-event handler: the SCI handler only queues the press, the ACPI thread emits it.
Control-method buttons (`PNP0C0C`, `PNP0C0E`) report through `Notify(0x80)`. QEMU's `system_powerdown` raises the
fixed power button on `pc` and q35: `[ACPI] power button pressed`. The power button takes `/dev/input/event2`, so USB
input devices start at `event3`.

The lid (`PNP0C0D`) is a "Lid Switch" evdev device (product 5) with the `EV_SW` switch `SW_LID` (1 = closed). Like
Linux it evaluates `_LID` at boot and on every `Notify(0x80)` and reports the state, so a missed close and open pair
still ends right; `EVIOCGSW` returns the current state. What a closed lid does (suspend) is the desktop's choice. `acpi_lid_state()` gives the last state to Linux GPU drivers (`acpi_lid_open`,
[linux-driver-compatibility.md](linux-driver-compatibility.md#hybrid-graphics-vga_switcheroo-and-the-lid)).

During sleep a button press or an opening lid ends s2idle and is the wake reason for S3; the `_PRW` wake GPEs of the
buttons, the lid and the PS/2 keyboard and mouse are enabled for S3 ([sleep.md](sleep.md)).

### Batteries and AC adapters (`kernel/hal/platform/acpi/devices/acpi_power_supply.c`)
Follows Linux `drivers/acpi/battery.c` and `ac.c`, with the same `/sys/class/power_supply` ABI that UPower reads:
- **AC adapter** (`ACPI0003`): `_PSR` at boot and on `Notify(0x80)`; `type` = `Mains`, `online`. An AC event also
  re-reads every battery, because the charge state changes with it.
- **Battery** (`PNP0C0A`): `_STA` bit 4 says present; `_BIX` (else `_BIF`) gives the units, capacities, voltage,
  cycle count and strings; `_BST` the state, rate, remaining charge and voltage. `Notify(0x80)` re-reads `_BST`,
  `0x81` also the information. `_BTP` is set to the design warning level, so the firmware notifies below it. While
  the battery discharges, a timer re-reads it every 60 s (firmware does not notify every change); on AC no timer runs.
- **Files**: `type`, `status` (Linux order: discharging, charging, charge limiting, full, else "Not charging"),
  `present`, `technology` (from the battery type string), `cycle_count`, `voltage_min_design`, `voltage_now`,
  `energy_full_design`, `energy_full`, `energy_now`, `power_now` (mWh units) or the `charge_*` and `current_now`
  names (mAh units), `capacity` (percent of the last full charge, rounded), `capacity_level`, `model_name`,
  `manufacturer`, `serial_number`. Values are in micro units; an unknown value reads as `ENODEV`, like Linux. The
  device directory is `/sys/devices/LNXSYSTM:00/LNXSYBUS:00/PNP0C0A:<n>/power_supply/<name>`, the name is the ACPI
  object name without trailing `_` (`BAT0`, `AC`), linked from `/sys/class/power_supply/`.
- **Critical battery**: when a discharging battery reaches its design low level or `_BST` flags it critical, the
  kernel runs the orderly power-off (`[POWER] battery critically low: shutting down`); Linux leaves this to UPower.
- **Binding and uevents**: the `battery` and `ac` drivers on the acpi bus bind the `PNP0C0A` and `ACPI0003` devices
  ([driver-model.md](driver-model.md#acpi-devices)). Each class device sends the `POWER_SUPPLY_*` variables UPower reads
  and a `change` uevent when a battery's percent or state or the AC state changes (the change events were only
  reviewed, QEMU's test SSDT is static; the variables are checked in step 20).
- Not done yet: charge thresholds, `_BMC`/`_BMD` calibration.

### Backlight (`kernel/hal/platform/acpi/devices/acpi_video.c`)
A display output (a device with `_BCL` and `_BCM`, bus name `LNXVIDEO`) gets `/sys/class/backlight/acpi_video<N>`:
`brightness` is an index into the sorted `_BCL` levels (after the two AC and battery defaults, like Linux's
`acpi_video`), `max_brightness` the last index, `actual_brightness` the index of the `_BQC` level, `type` is `firmware`.
Writing calls `_BCM`. Notify 0x86 and 0x87 send `KEY_BRIGHTNESSUP` and `KEY_BRIGHTNESSDOWN` from a "Video Bus" evdev device;
user space sets the brightness. The driver writes the last level again on resume. When a GPU driver in the Linux
shim registers its native backlight (PWM, DPCD), the `acpi_video` class devices leave sysfs and later outputs get none,
as Linux prefers the native one; the keys stay
([linux-driver-compatibility.md](linux-driver-compatibility.md#backlight)). Not done: the output switch keys
(0x80-0x85) and `_DOS`.

### Embedded controller (`kernel/hal/platform/acpi/devices/acpi_embedded_controller.c`)
The controller comes from the ECDT (boot-time description, ACPI 6.5 section 5.2.16) or else the first `PNP0C09` device
with two I/O ports in `_CRS` (data, then command/status) and an integer `_GPE`, as in Linux `drivers/acpi/ec.c`. It
gets the EC address space handler before namespace initialization, so `_REG` and `_INI` can already use it.
- Transactions (read 0x80, write 0x81, query 0x84) run one at a time under a sleeping lock and block on a wait queue
  until IBF clears or OBF sets. The GPE wakes the queue on each status change; a one-tick timeout covers controllers
  that raise no interrupt for it (Linux polls too). A transaction gives up after 500 ms. Fields wider than a byte take
  one transaction per byte.
- `SCI_EVT` in the status register queues the query work on the ACPI thread: it sends query commands and runs the
  returned `_Qxx` method under the controller until the query value is 0 (at most 32 per event). `_GLK` makes the
  query take the ACPI global lock, which the firmware also uses.
- QEMU has no embedded controller; this path needs a real laptop (PWR-7 battery and lid events go through it).

### INTx routing from `_PRT` (`kernel/hal/platform/acpi/acpi_pci_routing.c`)
`acpi_pci_interrupt_line(device, &line)` follows Linux `acpi_pci_irq_lookup`. It finds the namespace node of the
device's bus (host bridges by `PNP0A03`/`PNP0A08` and `_BBN`, bridges by `_ADR = device << 16 | function`) and looks up
the slot and pin in that bus's `_PRT`. Without an entry it moves up to the parent bridge and swizzles the pin
(`(pin + device) % 4`). An entry with no source names a GSI (level, active-low). An entry with a link device takes the
GSI, trigger and polarity from the link's `_CRS` (IRQ or Extended IRQ descriptor). Cost: one `_PRT` evaluation per
bridge level, done once per INTx device at attach time, never on an interrupt. QEMU q35 routes `GSIA`-`GSIH` to GSI
16-23 (level, active-high); `pc` routes `LNKA`-`LNKD` to IRQ 5, 10 and 11.

A link device that the firmware left disabled (no IRQ in `_CRS`) is enabled like Linux `acpi_pci_link_allocate`: the
first IRQ descriptor of `_PRS` is narrowed to the possible IRQ with the lowest penalty (Linux's table: timer, keyboard
and cascade never, serial/parallel/RTC rarely, mouse/FPU/IDE seldom, 9-11 preferred, plus one share per link and for
the SCI) and written with `_SRS`, then `_CRS` is read again: `[ACPI] interrupt link enabled through _SRS on IRQ n`.
SeaBIOS and OVMF enable every link on QEMU, so this path runs on real machines only.

## Shutdown and reboot (`kernel/power/system_power.c`, `kernel/hal/platform/acpi/acpi_power.c`)
`reboot(2)` (syscall 169) follows Linux `kernel/reboot.c`: `EPERM` unless uid 0 (CAP_SYS_BOOT), `EINVAL` for a wrong
magic pair (`0xfee1dead` and one of the four dates), then the command: `RESTART`, `RESTART2` (the string must be
readable), `HALT`, `POWER_OFF`; `CAD_ON`/`CAD_OFF` return 0, `SW_SUSPEND` is `ENOSYS` (no hibernation yet, GAP-3),
anything else `EINVAL`. Like Linux the syscall itself neither signals processes nor unmounts: init or busybox does
that and calls `sync()` first.

`system_power_down(action)` is the kernel half (Linux `kernel_power_off`/`kernel_restart`), run once, in thread context:
1. Move to CPU 0 (Linux `migrate_to_reboot_cpu`), log `[POWER] powering off` / `restarting` / `halting`.
2. `network_shutdown()`: a DHCPRELEASE for every bound lease (RFC 2131 4.4.6), then the NIC transmit queues
   drain.
3. `vfs_sync_all()`: dirty pages, every filesystem's sync (journal commit, FAT clean flag) and the disk cache flushes.
4. `block_shutdown_all()`: stops and drains every disk's request queue, flushes the disk, calls its `shutdown` hook (NVMe: normal shutdown through `CC.SHN`,
   waiting up to 5 s for `CSTS.SHST`; the status is re-read once per tick because NVMe gives no interrupt for it), then
   leaves the queues stopped so nothing reaches a disk again (Linux `device_shutdown`).
   `device_shutdown_all()` then runs the driver `shutdown` hooks (NICs, AHCI, xHCI, HDA, NVMe) and clears PCI bus mastering
   ([driver-model.md](driver-model.md#shutdown)).
5. Power-off only: `uacpi_prepare_for_sleep_state(S5)` runs `_PTS(5)` and reads `\_S5` through the interpreter.
6. `smp_stop_other_cpus()`: an IPI halts the other CPUs, which leave the online mask (Linux `stop_other_cpus`).
7. The machine, in Linux's x86 order. Power-off: ACPI S5 (`uacpi_enter_sleep_state`, `[ACPI] entering S5 (power
   off)`), then EFI `ResetSystem(EfiResetShutdown)`, then halt. Restart: the FADT reset register (`uacpi_reboot`: I/O,
   memory or PCI configuration space), the 8042 reset pulse, EFI `ResetSystem(EfiResetCold)`, then a triple fault.

Power button: the press goes to its evdev node (`KEY_POWER`) for the desktop to act on. If no open file reads that
node, the kernel falls back like Linux `orderly_poweroff`: a kernel thread sends SIGTERM to every process, waits 1 s
(busybox init's grace time), sends SIGKILL, then runs `system_power_down(SYSTEM_POWER_OFF)`.

Not done yet: shutdown hooks for network cards and other DMA devices (they come with the driver model, PWR-3), and
the DHCPRELEASE the network stack wants to send before power-off (NET-4 has no hook for it yet).

## Interrupt vectors
| Vector | Use |
|--------|-----|
| 0-31 | CPU exceptions: personality hooks first (page faults, signals), then a fatal user fault ends the thread and a kernel fault panics ([logging.md](../kernel/logging.md)) |
| 2 | NMI: own entry `nmi_entry`; a panic or kexec parks the other CPUs with it ([logging.md](../kernel/logging.md#nmi), [crash-capture.md](../kernel/crash-capture.md#panic)) |
| 32-47 | ISA IRQ n on vector 32 + n, through the IOAPIC (PIT 32, keyboard 33, mouse 44) |
| 48-239 | dynamic: `idt_allocate_vector()` (MSI/MSI-X, PCI INTx lines, the ACPI SCI) |
| 0xF0 | LAPIC timer, one-shot (timer events, slice end) |
| 0xF1 | reschedule IPI (no handler: the interrupt return reschedules) |
| 0xF2 | TLB shootdown IPI |
| 0xFF | LAPIC spurious (no EOI) |

Every device vector enters `interrupt_common` (`kernel/arch/x86_64/irq.asm`). The stub does `swapgs` when it interrupted ring 3,
saves a full `trap_frame_t` and calls `interrupt_dispatch(frame)`. That function runs the registered handler and
then sends the LAPIC EOI. A handler has the type `void handler(void *context)`. It runs with interrupts disabled on the
interrupted thread's kernel stack (16 KiB, with a guard page below), so it must be short, must not block and must not allocate. To hand work to a
thread, wake a wait queue. On the way back to ring 3 the stub lets the scheduler switch threads and deliver signals.

ISA devices call `idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + irq, handler, context)`, then
`io_apic_route_legacy_irq(irq, vector)`. The MADT overrides are applied there (on QEMU, IRQ0 → GSI 2). Every IOAPIC
input starts masked and is delivered to the bootstrap CPU.

## Clock and timers
The PIT runs in mode 2 (rate generator) at 100 Hz only during calibration; square-wave mode 3 raised two interrupts per
period through QEMU's IOAPIC. For 10 PIT ticks the kernel sleeps in `hlt` and reads the TSC, the HPET and the LAPIC
timer (divide by 16) at each edge, then masks the PIT for good. The clock source (invariant TSC, else HPET), the
one-shot LAPIC timer (TSC-deadline mode when available), the per-CPU timer queues, the CMOS RTC and ARAT are described
in [../scheduler.md](../kernel/scheduler.md#tickless-time).

The CMOS RTC alarm (`kernel/hal/platform/time/rtc.c`, Linux `rtc-cmos`) is `/sys/class/rtc/rtc0/wakealarm`: the alarm
registers (seconds, minutes, hours; no day field, so at most a day ahead), AIE in register B and IRQ 8 through the
IOAPIC; the interrupt reads register C and reports a wake event. For S3 the PM1 `RTC_EN` bit is set while an alarm is
armed, so the RTC wakes the machine. All CMOS access is under `cmos_lock` (irqsave spinlock).

## PCI configuration access (`kernel/hal/bus/pci.c`)
If the MCFG has a segment-0 region, configuration space goes through ECAM. Each bus's 1 MiB window is mapped with
`vmm_map_mmio` on first use. Without an MCFG (QEMU `pc`), ports 0xCF8/0xCFC are the fallback. Offsets are 16-bit, so
extended configuration space (0x100-0xFFF) can be read through ECAM. Port I/O returns all ones above 0xFF.
Enumeration walks PCI-to-PCI bridges (secondary bus number) instead of probing all 256 buses.
- `pci_read_bar` sizes a BAR with memory and I/O decoding off (as Linux `__pci_read_base` does), so the all-ones probe
  never makes the device claim a stray range; it reports I/O, 64-bit and prefetchable. `pci_bar_address` reads the
  address alone, for devices that are already decoding (MSI-X tables, the primary display).
- `pci_find_extended_capability` walks the PCIe extended list from 0x100 (ECAM only), bounded like Linux.
- `pci_function_reset` does a PCIe function level reset: it waits for pending transactions, sets Initiate FLR, sleeps
  100 ms per try (up to 10) until the function answers, then restores the 64-byte header with the command register
  last. It returns 0 when the function has no FLR. Tests: [gpu-testing.md](gpu-testing.md).

## MSI and MSI-X for drivers
Messages go to the bootstrap CPU's LAPIC (`0xFEE00000 | apic_id << 12`) and are fixed, edge-triggered and carry the
vector as data. Enabling MSI or MSI-X also sets the command register's INTx-disable bit.

```c
static void nic_interrupt(void *context) {           /* interrupt context: acknowledge, then wake */
    struct nic *nic = context;
    nic->cause = mmio_read(nic, ICR);
    wait_queue_wake_all(&nic->receive_wait_queue);
}

/* Simple case: one vector, MSI-X entry 0 if the device has MSI-X, else MSI, else INTx. Logs the choice. */
pci_interrupt_mode_t mode = pci_attach_interrupt(device, nic_interrupt, nic);
if (mode == PCI_INTERRUPT_NONE) { /* no interrupt at all: the driver polls on a timeout */ }
pci_detach_interrupt(device, nic_interrupt, nic);    /* error and removal paths */

/* Several queues: one vector per MSI-X table entry. */
for (uint16_t queue = 0; queue < queue_count && queue < pci_msix_table_size(device); queue++) {
    int queue_vector = idt_allocate_vector(queue_interrupt, &queues[queue]);
    pci_enable_msix(device, queue, (uint8_t)queue_vector);
}
```
`pci_enable_msi` programs a single message (no multiple-message mode) and clears the per-vector mask if there is one.
`pci_enable_msix` maps the table from the BAR (read without the size probe) and caches the mapping per device. It
masks the function while it writes the entry, then unmasks the entry. Both functions were checked by hand in QEMU
q35 with an e1000e (MSI and MSI-X entry 0, raised with the ICS register).

`pci_attach_interrupt` prints `[PCI] 00:08.0 (8086:2668) interrupt: MSI vector 51`. `pci_attach_interrupt_without_msix`
skips MSI-X for devices whose MSI-X mode needs per-cause routing that the driver does not program (igc).

The INTx fallback takes the IOAPIC line from `_PRT` first and from the firmware's interrupt-line register (with the
MADT overrides) second, and logs which one it used:
`[PCI] 00:04.0 (8086:293e) interrupt: INTx vector 51 GSI 20 (ACPI _PRT, level, active high)`. Each GSI in use has one
entry in `intx_lines[16]` (an `io_apic_line_t` with trigger and polarity, one vector, up to 4 sharers). The handler is
installed before the line is unmasked; the last sharer to leave masks the line and frees the vector. The line is shared
and level-triggered, so every handler checks and acknowledges its own device. `virtio_transport_attach_interrupt` (`kernel/hal/bus/virtio.c`) accepts
MSI-X (every queue on table entry 0, no config-change vector) or INTx (it reads the ISR register), but not plain MSI, which
virtio does not define.

Users (S7): NVMe, AHCI, virtio-blk, virtio-net, e1000, e1000e, RTL8139, r8169, igc, xHCI, HDA and virtio-snd. Each
handler acknowledges the device and wakes a wait queue, or asks the kernel services thread (below) for the work that
must run in thread context. Without an interrupt, each driver falls back to sleeping on its wait queue with a one-tick
deadline, so nothing spins.

## Kernel services thread (`kernel/core/kernel_services.c`)
Interrupt handlers cannot take the kernel lock, so they cannot wake Linux poll and read waiters themselves.
`kernel_services_request(flags)` is interrupt-safe: it ORs the flags into a pending mask and wakes the thread, which
otherwise sleeps with no timeout. `KERNEL_SERVICE_IO_NOTIFY` wakes the wait queues that interrupt handlers and timer callbacks deferred
(`linux_wait_queue_wake_deferred`: evdev, devfs input, the ALSA timer, timerfd, the kernel log, console input), `KERNEL_SERVICE_SOUND` runs
`sound_service()` (PCM pointers, then each stream's queue),
`KERNEL_SERVICE_THERMAL` re-reads the thermal zones whose `_TZP` or passive sampling period ran out,
and `KERNEL_SERVICE_LOG_SCREEN` draws new kernel log records on the recovery screen ([logging.md](../kernel/logging.md#consoles)).
Nothing in it polls on a timer. The thread runs without the kernel lock; only the reaper (process teardown),
`sound_service()` (the card list changes on USB hot-plug) and the deferred wakes of `KERNEL_SERVICE_IO_NOTIFY`
(io_uring hooks need the kernel lock; without it they would be deferred again forever) still take it around their own work.

## SMP (`kernel/hal/cpu/smp/smp.c`)
Limine starts the APs, and they wait for a `goto_address`. For each AP, `smp_initialize` allocates a 16 KiB stack,
then writes `goto_address = smp_application_processor_entry`. The AP switches to its stack (`smp_entry.asm`), loads
`kernel_pagemap`, runs `cpu_initialize_current(index)` (its own GDT, TSS and `per_cpu_t` from `per_cpu_blocks[]`),
enables its LAPIC and one-shot timer, sets its bit in `per_cpu_online_mask`, sends the BSP a reschedule IPI and enters
`sched_idle()`. The BSP sleeps in `hlt` until all APs are up (at most one second) and prints
`[SMP] N CPUs online, threads run on all of them`. Threads run on every CPU; see [../scheduler.md](../kernel/scheduler.md).
APs can go offline and come back through the real-mode trampoline (S3; [../scheduler.md](../kernel/scheduler.md#cpu-offline-and-online)).

## Spinlocks, wait queues
`kernel/hal/cpu/spinlock.h` has `spinlock_acquire/release` and the interrupt-safe `spinlock_acquire_save` and
`spinlock_release_restore`. Use the `_save` form for any lock that an interrupt handler also takes.

Each CPU has its own run queue lock, each wait queue has its own lock, and every thread saves its own RFLAGS across
`context_switch`, so no thread inherits the interrupt flag of whichever thread switched to it. Kernel code also runs
under the sleeping kernel lock, which interrupt handlers never take. The lock order is in
[../scheduler.md](../kernel/scheduler.md#lock-order).

```c
static wait_queue_t buffer_wait_queue = WAIT_QUEUE_INITIALIZER;
static int buffer_has_data(void *context) { return head != tail; }     /* cheap read: runs under the lock */
wait_queue_wait(&buffer_wait_queue, buffer_has_data, NULL);          /* thread context only */
wait_queue_wake_all(&buffer_wait_queue);                             /* thread or interrupt context */
```
`wait_queue_wait` checks the condition and blocks while it holds the lock, so a wake-up between the check and the
block can't be lost. If the idle context (kmain) calls it, it sleeps in `hlt` instead. The kernel services thread is one user.

## Idle
Every CPU ends in `sched_idle()`. A ready thread, or one the CPU's queue can steal, is switched to. Otherwise the CPU
programs only its next timer event (no periodic tick) and enters the idle state the governor picks, with interrupts
off until the state itself enables them (`sti; hlt`, MWAIT or an I/O C-state), so a wake-up interrupt can't slip in
between the check and the wait. States, governor and `/sys` statistics: [../scheduler.md](../kernel/scheduler.md#idle-states-halcpucpu_idlec-halplatformacpi_processorc).
With the GUI off an idle system takes no timer or device interrupts at all ([../scheduler.md](../kernel/scheduler.md#measured-qemu-q35-4-cpus-tcg)).

## CPU frequency and thermal
GAP-4. The code is in `kernel/hal/platform/cpu_power/cpu_frequency.c` (policies, governor, sysfs), `cpu_frequency_drivers.c` (backends),
`thermal.c` (ACPI thermal zones), `acpi_processor.c` (processor objects to CPU indexes) and `kernel/hal/cpu/power/thermal_throttle.c`.

**Drivers**, probed in this order; the first that works drives every CPU, and its name is Linux's `scaling_driver`:
| Driver | Hardware | How it sets a frequency |
|--------|----------|-------------------------|
| `intel_cpufreq` | Intel HWP (CPUID.06H:EAX bit 7) | `IA32_PM_ENABLE` = 1 on each CPU; `IA32_HWP_REQUEST` min = lowest, max = policy maximum, desired = governor choice, EPP by the power source (Intel SDM vol. 3 section 15.4). One HWP level = 100 MHz, as intel_pstate assumes on non-hybrid cores |
| `amd-pstate` | AMD CPPC MSRs (CPUID 0x80000008 EBX bit 27) and a `_CPC` | `MSR_AMD_CPPC_ENABLE` = 1, levels from `MSR_AMD_CPPC_CAP1`, nominal frequency from `_CPC`; `MSR_AMD_CPPC_REQ` max/min/desired |
| `cppc_cpufreq` | ACPI `_CPC` revision 2/3 (ACPI 6.5 section 8.4.6) | DesiredPerformance register; registers in SystemMemory, SystemIO or functional fixed hardware (an MSR read-modify-write); the optional Enable register is set. Needs Highest, Nominal, Lowest Performance and Nominal Frequency |
| `acpi-cpufreq` | ACPI `_PSS` + `_PCT` (section 8.4.7) | `_PSS` Control value to the `_PCT` control register; functional fixed hardware means `IA32_PERF_CTL` bits 15:0 (Intel) or `MSR_AMD_PERF_CTL` (AMD). `_PPC` caps the maximum, again on `Notify(processor, 0x80)` |

The HWP and CPPC drivers write the energy performance preference with every request: `balance_performance` (0x80) on AC, `balance_power` (Intel 0xC0, AMD 0xBF) on battery. The AC adapter driver calls `cpu_frequency_power_source_changed()`; `energy_performance_preference` in the policy directory shows the current one.

With none of them (QEMU without a test table), the log says `[CPUFREQ] no HWP, CPPC or _PSS` and nothing runs.
Capabilities are read on the bootstrap CPU and assumed equal on every core (hybrid CPUs are GAP-5). Every CPU has its
own policy: `_PSD` coordination domains are not read, which is right for HW_ALL (hardware picks the domain maximum)
but not for SW_ALL. `_CPC` registers in PCC (the mailbox) are not supported, so those platforms fall back to `_PSS`.

**Governor.** schedutil without frequency invariance, as Linux `get_next_freq`: `target = 1.25 x current x
utilization / 1024`, then the lowest supported frequency at or above it (`CPUFREQ_RELATION_L`) inside the limits.
It runs in the scheduler's utilization hook ([../scheduler.md](../kernel/scheduler.md#utilization-and-the-frequency-governor)),
on the CPU it decides for, at most once per rate limit (1000 transition latencies, at most 2 ms; 1 ms without a
latency), sooner when a limit changed. There is no governor timer: an idle CPU sleeps with whatever it had, and its
first event after waking sees the decayed utilization and picks the lowest P-state. The MSR or port write happens
right there (Linux fast switch). `performance` and `powersave` are also available. The first scheduler event on each
CPU runs the driver's per-CPU setup and the thermal interrupt setup; `cpu_frequency_initialize` sends every CPU a
reschedule IPI so it happens at boot. Limits: `scaling_min_freq`/`scaling_max_freq` as written, `_PPC`, and the
passive cooling step; `scaling_max_freq` shows the effective maximum.

**sysfs**, Linux layout: `/sys/devices/system/cpu/cpufreq/policy<N>/` with `affected_cpus`, `related_cpus`,
`cpuinfo_min_freq`, `cpuinfo_max_freq`, `cpuinfo_transition_latency`, `scaling_driver`, `scaling_governor` (writable),
`scaling_available_governors`, `scaling_cur_freq`, `scaling_min_freq` and `scaling_max_freq` (writable), plus
`scaling_available_frequencies` for `acpi-cpufreq`; `/sys/devices/system/cpu/cpu<N>/cpufreq` links to the policy.

**Thermal zones.** Every ACPI `ThermalZone` becomes `thermal_zone<N>` (`/sys/devices/virtual/thermal/`, linked from
`/sys/class/thermal/`) with `type` (`acpitz`), `temp` (millidegrees, `_TMP` read again on every read, 273.2 K = 0 C as
in Linux), `mode`, `policy`, `available_policies` and `trip_point_<K>_type`/`_temp` in Linux's order: critical, hot,
passive, active 0..9. On boot, on `Notify(zone, 0x80)` and on each poll the zone re-reads `_TMP` and then:
- at or above `_CRT`: log, `vfs_sync_all()`, `acpi_power_off()` (Linux `orderly_poweroff`);
- at or above `_HOT`: log only (no suspend yet, GAP-3);
- passive (`_PSV`, `_PSL`, `_TC1`, `_TC2`, `_TSP`): trend = `_TC1 x (Tn - Tn-1) + _TC2 x (Tn - Tpsv)` (ACPI 6.5
  section 11.1.5); above `_PSV` with a positive trend, each CPU in `_PSL` loses one cpufreq step per `_TSP`, and below
  `_PSV` it gets one back. A step is one `_PSS` state, or a tenth of the range for HWP and CPPC;
- active (`_ACx`/`_ALx`): a fan (PNP0C0B) runs while any zone is at or above an active trip that lists it; on means
  the `_PR0` power resources `_ON` and `_PS0`, off means `_PS3` and `_OFF`. Fans are `cooling_device<N>` with `type`
  (`Fan`), `max_state` (1) and `cur_state`.
`Notify(zone, 0x81)` and `0x82` re-read the trip points and device lists. A zone is polled only when its `_TZP` asks
for it or while passive cooling is engaged (every `_TSP`), through one timer event that wakes the services thread;
otherwise thermal costs nothing while idle. The sysfs trip files are created once; trips that appear later through
0x81 are used but not listed.

**Throttle events.** On CPUs with the thermal monitor (CPUID.01H:EDX bits 9, 22 and 29), each CPU programs its LVT
thermal entry and the high and low threshold interrupts of `IA32_THERM_INTERRUPT`, and sets TM1, unless firmware
routes the entry to SMI (as Linux `therm_throt.c`). The interrupt logs `[THERMAL] CPU<n>: core temperature above
threshold, cpu clock throttled` and `normal` on each PROCHOT change and counts the events in
`/sys/devices/system/cpu/cpu<N>/thermal_throttle/core_throttle_count`. Package-level events and HWP interrupts are not used.

**Needs real hardware (🟡).** QEMU has no HWP, CPPC MSRs, thermal monitor or `IA32_PERF_CTL`. Check on a bare-metal
Intel laptop: `[CPUFREQ] intel_cpufreq` at boot, `scaling_cur_freq` near `cpuinfo_min_freq` when idle and at the top
under `stress`, `IA32_HWP_REQUEST` (rdmsr 0x774) following it; on AMD Zen 2+: `[CPUFREQ] amd-pstate`; on an older
machine without either: `acpi-cpufreq` with the firmware `_PSS`; and a real `thermal_zone0/temp` that rises under load.
The throttle interrupt needs a CPU that reaches PROCHOT.

Locking of the ACPI and power code (uACPI kernel API, EC, batteries, thermal zones, backlight, cpufreq, RTC alarm),
without the kernel lock: [sleep.md](sleep.md#locking).

## Tests
`make test` step 4 (q35, `-smp 4`) checks `[ACPI] MADT: 4 CPUs`, `[APIC] IOAPIC routing active`,
`[TIMER] tickless: no periodic tick on idle CPUs`, `[PCI] ECAM configuration access` and `[SMP] 4 CPUs online`.
Step 10 tests the scheduler, SMP and timers ([../testing.md](../testing.md)), and with a test SSDT also cpufreq
through `_PSS` and the thermal zones; step 4 loads a `_CPC` table and step 18 a zone above `_CRT`
([../testing.md](../testing.md#acpi-test-tables)). Every boot runs the schedutil self-test against a fake driver. Step 17 adds a second HDA controller
with MSI turned off on q35 and checks that its INTx line comes from `_PRT` and that it plays. Steps 2 and 3 cover the
same code paths on `pc` (port I/O PCI, one CPU) and UEFI. These were checked by hand and are not in the suite: PS/2
keyboard and mouse IRQs through the IOAPIC (keys and mouse moves sent from the QEMU monitor), busybox `reboot -f` on
`pc`, q35 and UEFI (QEMU with `-no-reboot` exits after `[POWER] restarting`), the power button on UEFI and with 4 CPUs,
and a wait-queue wake-up from the keyboard IRQ.
Step 6 ends with busybox `poweroff -f`: `[POWER] powering off`, `[ACPI] entering S5`, then the host checks that the
FAT32 image has its clean flag and passes `fsck.fat -n`. Step 18 boots q35 with a QMP socket and sends
`system_powerdown` once its script ran: nobody reads the power button, so the kernel fallback powers off. Its test
SSDT (`tools/test/acpi/acpi_test_table.asl`, compiled with `iasl`, loaded with `-acpitable`) adds a discharging battery
at 75 %, an offline AC adapter, an open lid and a `_CST` with an I/O C2; the boot checks the kernel lines and the
script prints `/sys/class/power_supply` and `cpuidle` values.
