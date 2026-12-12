# Platform: ACPI, APIC, MSI, SMP, wait queues (phase H1)

This page explains how OcarinaOs finds the hardware platform, routes interrupts and starts the other CPUs.
It also covers how drivers get interrupts and how they block. The code lives in `hal/platform/` (ACPI, IOAPIC, system
timer), `hal/cpu/` (LAPIC, IDT, SMP, spinlocks), `hal/bus/pci.c` (ECAM, MSI) and `kernel/sched/sched.c` (wait queues, idle).

## Boot order (`kmain`)
1. `gdt_initialize_cpu(0)`, `idt_initialize()`: exception gates 0-31 and one stub per device vector 32-255.
2. `acpi_initialize()`: needs the HHDM (`vmm_init`). Boot stops if there is no MADT, because interrupts can't be routed.
3. `local_apic_initialize_bootstrap()`, `io_apic_initialize()`: the 8259 PIC is remapped to 0x20-0x2F and fully masked.
4. `system_timer_initialize()`: the PIT calibrates the LAPIC timer, then the LAPIC timer drives the 100 Hz `tick_count`.
5. `smp_initialize()`: starts the application processors (APs).
6. `pci_initialize()` picks ECAM or port I/O. Drivers then register their interrupts.
7. `kmain` ends in `sched_idle()`.

## ACPI (`hal/platform/acpi.c`)
The RSDP comes from the Limine RSDP request. The parser uses the XSDT when the RSDP revision is 2 or higher, otherwise
the RSDT, and it checks every checksum. `acpi_platform()` returns what it found:
- **MADT**: LAPIC address (with the 64-bit override entry), enabled CPUs (xAPIC and x2APIC entries), IOAPICs, and
  interrupt source overrides (ISA IRQ → GSI, polarity, trigger).
- **FADT**: PM1a/PM1b control ports, SMI command port, reset register. `acpi_power_off()` enters S5. `acpi_reset()`
  writes the reset register, then pulses the 8042 reset line.
- **MCFG**: ECAM regions. **HPET**: base address only, nothing uses the HPET yet.

There is no AML interpreter. The S5 sleep type comes from a byte scan of the DSDT for the `\_S5` package, which is
the usual approach without AML. Two things need AML later: the PCI `_PRT` (legacy INTx routing in APIC mode) and
ACPI events (SCI, power button). **Drivers must use MSI or MSI-X. Legacy PCI INTx is not routed.**

## Interrupt vectors
| Vector | Use |
|--------|-----|
| 0-31 | CPU exceptions (`exception_handler` prints and halts) |
| 32-47 | ISA IRQ n on vector 32 + n, through the IOAPIC (PIT 32, keyboard 33, mouse 44) |
| 48-239 | dynamic: `idt_allocate_vector()` (MSI/MSI-X) |
| 0xF0 | LAPIC timer (system tick) |
| 0xFF | LAPIC spurious (no EOI) |

Every device vector enters `interrupt_common` (`hal/cpu/irq.asm`). The stub does `swapgs` when it interrupted ring 3,
saves the caller-saved registers and calls `interrupt_dispatch(vector)`. That function runs the registered handler and
then sends the LAPIC EOI. A handler has the type `void handler(void *context)`. It runs with interrupts disabled on the
interrupted thread's kernel stack (4 KiB), so it must be short, must not block and must not allocate. To hand work to a
thread, wake a wait queue.

ISA devices call `idt_register_handler(IDT_VECTOR_LEGACY_IRQ_BASE + irq, handler, context)`, then
`io_apic_route_legacy_irq(irq, vector)`. The MADT overrides are applied there (on QEMU, IRQ0 → GSI 2). Every IOAPIC
input starts masked and is delivered to the bootstrap CPU.

## System tick
The PIT runs in mode 2 (rate generator). Square-wave mode 3 raised two interrupts per period through QEMU's IOAPIC,
which doubled the tick rate. `local_apic_timer_calibrate` sleeps in `hlt` for 10 PIT ticks and counts LAPIC timer
decrements (divide by 16), then the PIT input is masked and the LAPIC timer runs periodically on vector 0xF0. On QEMU
the result is about 625,000 counts per tick, and 100 ticks take 1.00 s of host time. A tickless idle (one-shot LAPIC
deadline) is future work.

## PCI configuration access (`hal/bus/pci.c`)
If the MCFG has a segment-0 region, configuration space goes through ECAM. Each bus's 1 MiB window is mapped with
`vmm_map_mmio` on first use. Without an MCFG (QEMU `pc`), ports 0xCF8/0xCFC are the fallback. Offsets are 16-bit, so
extended configuration space (0x100-0xFFF) can be read through ECAM. Port I/O returns all ones above 0xFF.
Enumeration walks PCI-to-PCI bridges (secondary bus number) instead of probing all 256 buses.

## MSI and MSI-X for drivers
Messages go to the bootstrap CPU's LAPIC (`0xFEE00000 | apic_id << 12`) and are fixed, edge-triggered and carry the
vector as data. Enabling MSI or MSI-X also sets the command register's INTx-disable bit.

```c
static void nic_interrupt(void *context) {           /* interrupt context: acknowledge, then wake */
    struct nic *nic = context;
    nic->cause = mmio_read(nic, ICR);
    wait_queue_wake_all(&nic->receive_wait_queue);
}

/* Simple case: one vector, MSI-X entry 0 if the device has MSI-X, otherwise MSI. */
int vector = pci_attach_interrupt(device, nic_interrupt, nic);
if (vector < 0) { /* no MSI support: poll, INTx needs ACPI _PRT */ }

/* Several queues: one vector per MSI-X table entry. */
for (uint16_t queue = 0; queue < queue_count && queue < pci_msix_table_size(device); queue++) {
    int queue_vector = idt_allocate_vector(queue_interrupt, &queues[queue]);
    pci_enable_msix(device, queue, (uint8_t)queue_vector);
}
```
`pci_enable_msi` programs a single message (no multiple-message mode) and clears the per-vector mask if there is one.
`pci_enable_msix` maps the table from the BAR (read without the size probe) and caches the mapping per device. It
masks the function while it writes the entry, then unmasks the entry. Both functions were checked by hand in QEMU
q35 with an e1000e (MSI and MSI-X entry 0, raised with the ICS register). No driver in the tree uses them yet.

## SMP (`hal/cpu/smp.c`)
Limine starts the APs, and they wait for a `goto_address`. For each AP, `smp_initialize` allocates a 16 KiB stack and a
`per_cpu_t`, then writes `goto_address = smp_application_processor_entry`. The AP switches to its stack
(`smp_entry.asm`), sets EFER.NXE, loads `kernel_pagemap`, its own GDT and TSS (`gdt_initialize_cpu(index)`) and the
shared IDT. It points `MSR_GS_BASE` at its `per_cpu_t`, enables its LAPIC and increments the online count. The BSP waits
up to one second and prints `[SMP] N CPUs online`.

**Threads still run on the bootstrap CPU only.** APs idle in `sti; hlt`, and no interrupt is routed to them, so they
use no CPU. Before the scheduler can use them, the kernel needs:
- a per-CPU `current` thread and idle thread (today `current` in `sched.c` is global), and `per_cpu_data` accesses
  through GS instead of the BSP's global block (`sched.c`, fork/clone in `kernel/linux/syscalls.c`);
- per-CPU TSS.RSP0 updates (`gdt_set_tss_rsp0` only updates CPU 0) and the syscall MSRs, CR4.OSFXSR and EFER.SCE set
  on every AP;
- locks around the heap, PMM, VFS, fd tables, pipes, sockets and the network stack (or a big kernel lock as a first step);
- a TLB shootdown IPI for unmaps while a process runs on more than one CPU, and FS base (TLS) saved per thread;
- a reschedule IPI and timer preemption, so a woken thread can run on an idle AP.

## Spinlocks, scheduler lock, wait queues
`hal/cpu/spinlock.h` has `spinlock_acquire/release` and the interrupt-safe `spinlock_acquire_save` and
`spinlock_release_restore`. Use the `_save` form for any lock that an interrupt handler also takes.

One scheduler lock guards the run queue, thread states and every wait queue. `sched_yield` takes it with interrupts
off. The lock passes across `context_switch`: the resumed thread releases it, and a new thread releases it in
`thread_entry_trampoline` (`sched_thread_start`). So each thread keeps its own interrupt flag, and no thread inherits
the flag of whichever thread switched to it. Only `THREAD_READY` threads are picked.

```c
static wait_queue_t keyboard_wait_queue = WAIT_QUEUE_INITIALIZER;
static int buffer_has_data(void *context) { return head != tail; }     /* cheap read: runs under the lock */
wait_queue_wait(&keyboard_wait_queue, buffer_has_data, NULL);          /* thread context only */
wait_queue_wake_all(&keyboard_wait_queue);                             /* thread or interrupt context */
```
`wait_queue_wait` checks the condition and blocks while it holds the lock, so a wake-up between the check and the
block can't be lost. If the idle context (kmain) calls it, it sleeps in `hlt` instead. `kbd_getc` is the first user.

## Idle
`kmain` ends in `sched_idle()`. If a thread is ready, it switches to it. Otherwise it does `sti; hlt`. The `sti` shadow
means a wake-up interrupt can't arrive between the check and the `hlt`. Today the BSP rarely idles, because
`kernel_services_thread` (network + Wayland polling) and `boot_flow_run` loop on `sched_yield`. The network loop moves to
MSI + wait queues in phase H4.

## Tests
`make test` step 4 (q35, `-smp 4`) checks `[ACPI] MADT: 4 CPUs`, `[APIC] IOAPIC routing active`,
`[APIC] LAPIC timer calibrated`, `[PCI] ECAM configuration access` and `[SMP] 4 CPUs online`. Steps 2 and 3 cover the
same code paths on `pc` (port I/O PCI, one CPU) and UEFI. These were checked by hand and are not in the suite: PS/2
keyboard and mouse IRQs through the IOAPIC (keys and mouse moves sent from the QEMU monitor), `acpi_power_off` on `pc`
and q35 (QEMU exits), a wait-queue wake-up from the keyboard IRQ, and the tick rate against the host clock.
