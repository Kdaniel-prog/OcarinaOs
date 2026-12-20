# System sleep: s2idle and S3 (PWR-6)

Code: `kernel/power/sleep/` (the transition and `/sys/power`), `kernel/hal/cpu/suspend/` (CPU state),
`kernel/hal/cpu/smp/real_mode_trampoline.c` (the wake and CPU-online trampoline), `kernel/hal/platform/acpi/sleep/`
(ACPI S3, wake GPEs, LPS0), `kernel/hal/platform/time/rtc.c` (the wake alarm). One implementation, in the order of
Linux `kernel/power/suspend.c`; drivers take part only through their driver-model `suspend` and `resume`
([driver-model.md](driver-model.md#power)).

## User interface (Linux layout)
- `/sys/power/state` lists `freeze mem`. `freeze` is s2idle; `mem` is what `/sys/power/mem_sleep` selects.
- `/sys/power/mem_sleep` lists `s2idle` and, when the firmware has `\_S3` on fixed ACPI hardware, `deep`; the default is
  `deep` when it exists, like Linux. Any other value is `EINVAL`.
- `/sys/power/pm_test`: Linux's levels `none core processors platform devices freezer`. Each stops the transition at
  that point and goes back. s2idle with `core`, `processors` or `platform` is `EAGAIN`, as in Linux.
- `/sys/class/rtc/rtc0/{name,since_epoch,wakealarm}` (`rtc_cmos`): `wakealarm` takes Unix seconds or `+N`, shows the
  armed time, needs a `0` write before a second alarm (`EBUSY`) and refuses one more than a day ahead (`EINVAL`: the
  CMOS alarm has no day field). A time in the past disarms. No `/dev/rtc0` yet, so util-linux `rtcwake` does not run;
  its sysfs fallback sequence (`echo +N > wakealarm; echo mem > /sys/power/state`) works.

Concurrent writers to `state` get `EBUSY`; `pm_test` cannot change while a transition runs (see Locking).

## Transition
`system_sleep_enter()` (thread context, the writer of `/sys/power/state`):
1. **S3 only:** `\_TTS(3)`, then the thread pins itself to the bootstrap CPU.
2. **Freezer** (`cgroup_power_freeze`): every Linux thread but the caller is kicked (`linux_thread_kick`, see
   [scheduler.md](../kernel/scheduler.md#kicking-a-thread)) and parks at its return-to-user barrier. The kick wakes
   sleepers that hold no kernel lock (`futex`, `nanosleep`, poll and epoll waits) and sends a reschedule IPI to a thread
   running in user mode or in a lock-free system call on another CPU; `linux_return_work_pending` reports the freeze,
   so the lock-free return path takes the slow path and parks. A page fault under the address-space lock finishes and
   parks on its way out. The root cgroup counts parked threads; the freezer waits (5 s, then `EBUSY` and thaw) until
   every live Linux task except the caller is parked. NT and Mach processes are not frozen (they run only boot-time
   test programs).
3. **Devices:** `vfs_sync_all()`, the freezable kernel threads park (see Locking), every disk's request queue stops and
   drains (no request reaches a suspended disk), then `device_power_transition(platform)`: every device suspends children first,
   `platform` runs, every device resumes.
4. **Platform**: s2idle or S3 below. Resume runs back through the same stages; the thaw always runs, also after an error.

### s2idle
The LPS0 device (`PNP0D80`) gets the screen-off and entry `_DSM` calls (Intel, AMD and Microsoft UUIDs, the functions
its function 0 lists, Linux `drivers/acpi/x86/s2idle.c` order), then the caller sleeps on a wait queue; every CPU idles
in its deepest idle state through the normal idle loop. `system_sleep_wakeup_event()` ends it: a key or button press
on any evdev device or the PS/2 rings, a lid opening, the power or sleep button, the RTC alarm interrupt. Devices whose
driver keeps them powered as a wake source set `wakeup_armed` in `suspend` (the xHCI controller does for s2idle), and
the PCI bus then leaves them in D0. Timers keep running (no tick freeze yet).

### S3
1. `_PTS(3)` and the S3 sleep type through uACPI (`acpi_sleep_prepare`).
2. **Processors:** the bootstrap CPU saves its control state (CR0, CR4, EFER, XCR0, PAT, MTRRs) for the others, then
   takes every application processor offline ([scheduler.md](../kernel/scheduler.md#cpu-offline-and-online)).
3. **Core**, interrupts off: the IOAPIC redirection entries are saved, the clock stops (`system_timer_suspend` reads the RTC),
   a wake event that arrived meanwhile aborts with `EBUSY`. `cpu_suspend()` saves the callee-saved registers, the stack
   and CR3 (`suspend_context.asm`), the FPU (FXSAVE), the user FS and GS bases, writes the trampoline and calls
   `acpi_sleep_enter`, which sets the FACS waking vector (real mode, 32-bit field) and writes SLP_TYP/SLP_EN.
4. The firmware starts the vector in real mode. The trampoline (below 1 MiB, `real_mode_trampoline.asm`) enables A20,
   loads its GDT, CR4.PAE, its own page map (identity map of the first 2 MiB plus the kernel half), EFER.LME|NXE and
   CR0.PG|PE in one step, and far-jumps into 64-bit code, which loads the saved stack and jumps to
   `cpu_suspend_resume_entry`. That restores CR3 and the registers and returns into `cpu_suspend` a second time.
5. `cpu_control_state_restore` (CR4, XCR0, EFER, CR0, then MTRRs and PAT with caches disabled, Intel SDM 12.11.7.2),
   `cpu_resume_current` (microcode hook, GDT and TSS, IDT, GS base, syscall MSRs, `TSC_AUX`, machine-check banks), the user
   FS/GS bases and the FPU state. Then the chipset registers the firmware did not restore (below), ACPI's S0 sleep type
   and `SCI_EN`, the local APIC, the clock (`system_timer_resume`: HPET enable, clock re-based, wall clock moved on by the
   RTC time asleep, which also goes to `CLOCK_BOOTTIME`; the LAPIC timer again), the IOAPIC entries (8259 masked again),
   and the legacy devices: COM1, the 8042 command byte and mouse streaming, the RTC alarm, the BGA mode registers.
6. The application processors come back (INIT, STARTUP twice through the same trampoline, each loads the bootstrap
   CPU's control state), the trampoline page map is freed, the frequency drivers set up again, `_WAK`, `\_SST`, then the
   devices resume. `linux_time_resume()` republishes the vDSO clock page (TSC base, `CLOCK_BOOTTIME` offset) and
   `CLOCK_REALTIME`.

**The real-mode page.** `pmm_init` keeps the highest usable page below 1 MiB out of the allocator (Linux
`reserve_real_mode`). Only one transition runs at a time, so S3 and CPU online share it.

**Chipset quirk.** SeaBIOS's S3 resume path writes PCIEXBAR and the ICH9 PMBASE, ACPI_CNTL and RCBA through ECAM before it
has switched ECAM back on, so they stay at their reset values. `pci_chipset_suspend`/`resume` keep those registers (Q35
MCH `8086:29C0`, ICH9 LPC `8086:2918`) and write them back through port I/O; the log names how many it restored.

**Wake sources in S3:** the power and sleep buttons (fixed events), the RTC alarm (PM1 `RTC_EN`, set while an alarm is
armed), and the `_PRW` GPEs of the buttons, the lid, the PS/2 keyboard and mouse (`PNP0C0C`, `PNP0C0E`, `PNP0C0D`,
`PNP0303`, `PNP030B`, `PNP0F13`, Linux's default wake devices); other `_PRW` GPEs are set up for wake but left disabled.

## Driver resume
| Driver | Suspend | Resume |
|--------|---------|--------|
| virtio transport (`kernel/hal/bus/virtio.c`) | the driver resets the device | `virtio_transport_restore` negotiates the probe's features and the config vector again; `virtio_transport_restore_queue` programs each queue on its old rings, both indices at 0 |
| virtio-blk | reset (the block layer holds every transfer) | queue restored, `DRIVER_OK`; a failure marks the disk failed |
| virtio-net | reset (frames in flight are lost like on a link drop) | control, receive and transmit queues restored, every receive buffer posted again |
| virtio-snd | card lock taken, messages in flight dropped, reset | queues restored; prepared streams get `SET_PARAMS` and `PREPARE` again, running ones their messages and `START` |
| xHCI and the USB core (`kernel/drivers/usb/usb.c`) | s2idle: stays running and armed for wake. S3: the USB thread parks between jobs, the controller halts | a controller with its state kept runs again; one that lost it (S3, `CNR`/`HCE` or a changed `DCBAAP`) is reset, its rings programmed again and the slots freed. Hubs' children are detached; every root device is reset and checked against its device descriptor, gets its configuration and its interface drivers' `reset_resume` (HID: boot protocol, idle, interrupt endpoint; hub: power, ports looked at again; mass storage: bulk endpoints, unit ready). A device that changed or fails is detached and enumerated again, so one attached during sleep shows up as new |
| HDA | card locks taken, streams reset, link reset | controller reset, CORB/RIRB, interrupts; codecs back in D0, routes programmed, prepared streams prepared and running ones started again |
| BGA | Dispi registers kept | mode written back without clearing video memory (the last frame stays until the next redraw) |
| PS/2 | — | 8042 command byte, mouse defaults and streaming (syscore) |
| e1000, e1000e, igc, r8169, RTL8139, AHCI, NVMe | as before ([driver-model.md](driver-model.md#power)); real S3 checked for e1000e, AHCI and NVMe in QEMU |

virtio-gpu belongs to the GPU agent's DRM resume (not done: the display test uses the BGA).

## Locking
No part of a transition relies on the kernel lock (KLOCK-1); it quiesces the system with its own mechanisms, in
Linux's order:
1. **User threads**: the cgroup power freezer parks every Linux thread at its return-to-user barrier (see Transition).
2. **Kernel threads that drive devices** park between jobs after the sync (`kernel/power/sleep/thread_freezer.c`, Linux
   freezable kthreads). A thread registers its work wait queue at start (`system_sleep_freezable_register`), adds
   `system_sleep_freezing()` to its wait condition and calls `system_sleep_freezer_point()` at the top of its loop,
   holding no lock. `kernel_threads_freeze` sets the flag, wakes every registered queue and waits (5 s, else `EBUSY`
   and thaw) until all of them parked; `kernel_threads_thaw` clears it and waits until every one has left, so the next
   freeze counts from zero. The network thread is freezable, so no frame reaches a suspended NIC (user senders are
   frozen too). The USB thread parks through the xHCI suspend instead (it must keep running for s2idle). The ACPI
   thread keeps running (button and lid wake events come through it; uACPI serializes AML itself), and the kernel
   services thread keeps running too (its sound work waits on the card locks the sound drivers hold while suspended,
   its thermal work evaluates AML).
3. **Devices**: the disk request queues stop and drain, then the driver-model cycle under the hot-plug lock; each driver blocks its own
   entry points (card locks, the xHCI halt, the NIC reset).
4. **CPUs** (S3): every application processor goes offline
   ([scheduler.md](../kernel/scheduler.md#cpu-offline-and-online)), then the bootstrap CPU turns interrupts off.

State of the code itself:
- `settings_lock` (sleep lock, `sleep_sysfs.c`) guards `pm_test`, `mem_sleep` and `sleep_running`; a writer of
  `/sys/power/state` claims `sleep_running` under it and runs the transition without it, so only one transition runs
  and `pm_test` cannot change meanwhile. Everything in `system_sleep.c` is then owned by that thread.
- `wakeup_pending` and `sleep_target` are atomics: any context (interrupt handlers included) sets `wakeup_pending`
  before `wait_queue_wake_all`, and the s2idle wait checks it as its condition, so no wake is lost; a stale
  `sleep_target` read only means one extra wake.
- The RTC alarm registers and `alarm_seconds` are under `cmos_lock` (irqsave spinlock: the IRQ 8 handler takes it, the
  index port makes every CMOS access two steps); `wakealarm_lock` (sleep lock) makes a `wakealarm` write (busy check,
  alarm, PM1 `RTC_EN` through uACPI) one step.
- The USB thread pause uses a wait queue in both directions; `pause_requests` is only changed by the PM thread under
  the hot-plug lock. HDA and virtio-snd hold their card sleep locks from suspend to resume.
- The transition never takes the kernel lock. Today the writer of `/sys/power/state` enters with it because sysfs
  writes still take it; every wait in the transition sleeps and drops it, and nothing depends on it.

ACPI and power code around the transition, also without the kernel lock: uACPI's kernel API uses real primitives
(counting semaphores on wait queues for its mutexes and events, irqsave spinlocks, its own work thread); the EC
(`lock`, one transaction at a time, plus the ACPI global lock when `_GLK` says so), the batteries (a sleep lock per
battery) and the AC adapter (atomics) have their own locks; thermal zones and fans are under `thermal_lock` (sleep
lock: the services thread's polling and the ACPI thread's Notify both update them; uACPI runs Notify handlers without
its own locks, so the order is `thermal_lock`, then uACPI's); each backlight has a sleep lock around `_BCM` and its
level; the cpufreq policy fields that other threads write (user limits, governor, `_PPC` limit, thermal step) are
single words stored atomically, followed by the `limits_changed` flag and a reschedule IPI, and only the policy's own
CPU applies them; the PROCHOT counters are per CPU, written by that CPU's interrupt. Driver locks come after the VFS
lock in the lock order: sysfs files are added outside `thermal_lock`.

## Tests
Step 30 of `make test` (`tools/test/hardware/system_sleep.sh`, guest half `system_sleep_guest.sh`): q35 with
`-global ICH9-LPC.disable_s3=0`, 4 CPUs, virtio-blk, AHCI, NVMe and USB disks, virtio-net and e1000e, USB keyboard,
HDA and virtio-snd, the standard VGA (BGA). Cycles: S3 woken by the RTC alarm twice (a 3 s sleep pinned to CPU 3 must
end), S3 woken by QMP `system_wakeup` with a USB disk attached while suspended (it must appear as `/dev/sdc`), s2idle
woken by the RTC alarm, by a USB key press and by the power button. After each cycle the guest writes and reads a marker
on every disk, pings both gateways, checks `/sys/devices/system/cpu/online` is `0-3` and runs a thread on every CPU,
and plays through both sound cards (`alsa_test`: the DMA position must reach the written frames). The host then checks
the disk images, a QMP screenshot that is not one flat colour, and that no CPU or device reported a resume failure.

`tools/test/hardware/sleep_freezer.sh` checks the freezer and `pm_test` levels alone; `pci_resume.sh` the PCI D3hot
path; `device_cycle.c` the order and rollback of the device cycle on the host.

Real hardware (platform quirks, EC wake events, Modern Standby residency): [hardware-test-checklist.md](../hardware-test-checklist.md#system-sleep-s3-and-s2idle-pwr-6).

## Not done
- `/dev/rtc0` with the `RTC_WKALM_SET`/`RTC_AIE_ON` ioctls (util-linux and busybox `rtcwake` use them).
- s2idle freezes no timers and no tick (Linux `tick_freeze`), so periodic kernel timers still wake CPUs.
- Hibernation (`disk`) and `SW_SUSPEND` in `reboot(2)`.
- virtio-gpu and the DRM drivers' resume (GPU agent).
