# Crash capture and kexec (GAP-7)

A kernel panic saves the end of the console log to persistent storage. The next boot shows it in `/sys/fs/pstore`
with Linux's file names. `kexec_load` plus `reboot(LINUX_REBOOT_CMD_KEXEC)` boots a new kernel image without going
through the firmware. Both follow the Linux code they are named after: `fs/pstore/{platform,inode,ram}.c`,
`drivers/firmware/efi/efi-pstore.c`, `kernel/kexec*.c` and `arch/x86/kernel/{machine_kexec_64.c,relocate_kernel_64.S}`.

| File | Contents |
|------|----------|
| `kernel/core/panic.c` | `kernel_panic(format, ...)`: the one panic path (registers, call trace, panic screen: [logging.md](logging.md)) |
| `kernel/core/kernel_log.c` | 16 KiB ring of the latest console output, read newest first in whole lines |
| `kernel/core/command_line.c` | `key=value` words of the kernel command line (`panic=`, `ramoops.*`, `ocarina.self_test=`) |
| `kernel/vfs/pstore.c` | the panic dump (Linux `pstore_dump`) and the `/sys/fs/pstore` directory |
| `kernel/vfs/pstore_efi.c` | `efi_pstore` backend: one UEFI variable per dump part |
| `kernel/vfs/pstore_ram.c` | `ramoops` backend: dump zones in RAM that a warm reset keeps |
| `hal/platform/firmware.c` | UEFI variable services: `GetVariable`, `GetNextVariableName`, `SetVariable` |
| `kernel/core/kexec.c`, `kexec_relocate.asm` | the loaded image, its identity page map and the copy-and-jump code |
| `kernel/linux/reboot_syscalls.c` | `reboot(2)` and `kexec_load(2)` |
| `kernel/vfs/procfs.c` | `/proc/sysrq-trigger` (key `c` only) |

## Panic

`kernel_panic(format, ...)` replaces the old `cli; hlt` paths: fatal CPU exceptions (`Fatal exception`, `Kernel stack
overflow`), the stack protector, heap corruption with `HEAP_DEBUG`, `panic()` in the Linux driver shim and sysrq `c`.
It runs once; a second panic on any CPU halts that CPU at once.

1. Interrupts off, then `[PANIC] Kernel panic - not syncing: <reason>` on the panic console, with the task, registers and call trace ([logging.md](logging.md)).
2. `smp_stop_other_cpus`: an NMI to every other online CPU (`local_apic_send_nmi`). The NMI handler sees the stop
   request and parks its CPU in `cli; hlt` without returning, so NMIs stay blocked. The panicking CPU waits at most
   100 ms for the answers (like Linux's `smp_send_stop`), then drops the others from `per_cpu_online_mask`.
3. `---[ end Kernel panic - not syncing: <reason> ]---`.
4. `pstore_dump_panic` writes the log (below); the panic console text is part of it.
5. The `panic=N` command-line option, as in Linux: `0` (default) halts, `N < 0` resets at once, `N > 0` prints
   `Rebooting in N seconds..`, waits and resets (`acpi_reset`: FADT reset register, then the 8042).

The waits in steps 2 and 5 poll the clock: the machine is going down and nothing else can run. They are the only
polling loops on this path.

## Console log ring

`serial_putc` also appends every character (carriage returns dropped) to a 16 KiB static ring with one atomic
counter, so any CPU and any context can log without a lock. The panic dump reads it backwards with
`kernel_log_read_backward`: each call returns the newest whole lines before the previous chunk that fit the buffer,
like Linux's `kmsg_dump_get_buffer`; a line longer than the buffer is cut. 16 KiB holds Linux's default
`kmsg_bytes` (10 KiB). The full kernel log with levels, `/dev/kmsg` and `dmesg` is REL-2.

## pstore

### Dump

`pstore_dump_panic` is Linux's `pstore_dump` with reason `KMSG_DUMP_PANIC`. Each record is the header
`Panic#<count> Part<part>\n` plus the newest log text that fits the backend's buffer. Part 1 holds the newest text,
part 2 the text before it, and so on, until 10 KiB (`CONFIG_PSTORE_DEFAULT_KMSG_BYTES`) are written or the ring is
used up. `count` is the dump number of this boot (1 for the first panic). Records are not compressed.

### Backend choice

At boot `pstore_initialize` picks **efi_pstore** when the firmware's variable services answer, otherwise
**ramoops** when its region is usable, otherwise none (`[pstore] no persistent storage backend`). It logs
`[pstore] Registered <backend> as persistent store backend` and, when the last boot left records,
`[pstore] previous boot crashed: N record(s) in /sys/fs/pstore`.

### efi_pstore (UEFI)

- One non-volatile variable (attributes NV, BS, RT) per part, GUID `LINUX_EFI_CRASH_GUID`
  `{cfc8fc79-be2e-4ddc-97f0-9f98bfe298a0}`, name `dump-type<type>-<part>-<count>-<seconds>-<C|D>`, at most 1024 bytes
  (`efi_pstore.record_size` default). A Linux kernel on the same machine reads them, and we read Linux's, including the
  older name forms without the data type or without the count.
- Record id: `(seconds * 100 + part) * 1000 + count` (Linux `generic_id`), so the files are
  `/sys/fs/pstore/dmesg-efi_pstore-<id>`. A record a Linux kernel stored compressed keeps the suffix `.enc.z`
  (we have no inflate).
- Runtime calls (`firmware.c`) run on an identity page map built once at boot, with interrupts off, the FPU state saved
  with `fxsave` (firmware code may use SSE registers of the calling user thread) and one busy flag: a second caller,
  such as a panic during a call, gets `-EBUSY` instead of reentering the firmware. The map costs one page per GiB of
  address space up to the highest memory map entry (at least 4 GiB), plus two pages.
- Erasing writes the variable with size 0. BOOT-3 replaces the physical-mode calls with `SetVirtualAddressMap` and
  adds `efivarfs`.

### ramoops (BIOS, or no EFI variables)

- Region: `ramoops.mem_address` and `ramoops.mem_size` (Linux's module parameters, also accepted on our kernel command
  line); defaults 0x0F000000 and 64 KiB. 240 MiB is usable RAM on any machine with 256 MiB or more, and Limine
  allocates from the top of memory, so the region stays untouched between boots in practice. It is used only when the
  memory map lists it as usable; `pstore_reserve_memory` (before `pmm_init`) keeps it from the page allocator with
  `pmm_reserve_before_init`. The region is reserved on UEFI too, so ramoops can stand in when the variable services
  fail; that costs 64 KiB.
- Layout as in Linux: zones of `ramoops.record_size` bytes (default 4096, rounded down to a power of two), each starting
  with `struct persistent_ram_buffer` (`sig` = `0x43474244` "DBGC" for dmesg zones, `start`, `size`) followed by
  the data ring. A dump zone holds `====<seconds>.<microseconds>-D\n` and then the record. Only part 1 of a dump is
  kept, so a crash is never split across zones; zones are written round-robin from zone 0 each boot.
- After writing, `wbinvd` makes sure the reset finds the data in RAM. A zone with a wrong signature or a bad
  `start`/`size` is reset at boot; a valid one becomes `/sys/fs/pstore/dmesg-ramoops-<zone>`.
- QEMU keeps RAM over a reset; on real hardware most machines keep it over a warm reset, not over a power cycle.

### /sys/fs/pstore

- A directory with its own operations inside the `/sys` ramfs (no `mount` needed, so it does not appear in the mount
  table), mode 0750. Each record is a read-only file (0444, uid 0) whose modification time is the dump time.
  File names are Linux's: `<type>-<backend>-<id>[.enc.z]`, with type names in `enum pstore_type_id` order (`dmesg`,
  `mce`, `console`, ...).
- `unlink` (Linux `pstore_unlink`) erases the backend copy first and fails with its error if that fails; the file's
  data stays readable through descriptors that are still open and is freed with the last one.
- Records are a list in insertion order. Its length is bounded by the backend's storage (a few dozen at most), so lookup
  and `readdir` scan it; the `readdir` cursor is the record's insertion number, so removing a record during a listing
  skips nothing. Inode numbers start at 2^48 so they never equal a ramfs inode number.

### /proc/sysrq-trigger

Mode 0200, write-only, as in Linux. Writing `c` prints `sysrq: Trigger a crash` and dereferences NULL in kernel mode, which panics with
`Fatal exception #PF Page Fault: kernel NULL pointer dereference`; any other key prints the help line `sysrq: HELP : crash(c)`. Other SysRq keys and the
keyboard combination are not implemented.

## kexec

### kexec_load

`kexec_load(entry, nr_segments, segments, flags)` (syscall 246) checks in Linux's order and with Linux's errno values:

| Check | Error |
|-------|-------|
| caller is not uid 0 (`CAP_SYS_BOOT`) | `EPERM` |
| flags outside `KEXEC_ON_CRASH`, `KEXEC_UPDATE_ELFCOREHDR`, `KEXEC_CRASH_HOTPLUG_SUPPORT` and the architecture field (`KEXEC_PRESERVE_CONTEXT` needs `CONFIG_KEXEC_JUMP`) | `EINVAL` |
| more than 16 segments | `EINVAL` |
| architecture neither `KEXEC_ARCH_DEFAULT` nor `KEXEC_ARCH_X86_64` | `EINVAL` |
| segment list unreadable | `EFAULT` |
| `KEXEC_ON_CRASH` with segments (no `crashkernel=` memory is ever reserved) | `EADDRNOTAVAIL` |
| destination not page aligned, wrapping, or at or above 2^46 - 1 | `EADDRNOTAVAIL` |
| destinations overlap, or `bufsz > memsz` | `EINVAL` |
| one segment or all segments together above half of RAM | `EINVAL` |
| segment data unreadable | `EFAULT` |
| another load running | `EBUSY` |

`nr_segments = 0` unloads the image. A new image replaces the old one only after it loaded completely.

Loading copies every page of every segment into a **source page** (zero-filled past `bufsz`) and records it in a list of
64-bit entries, as Linux does: `IND_DESTINATION` sets the next destination, `IND_SOURCE` copies one page there and moves
on a page, `IND_INDIRECTION` continues in another entry page, `IND_DONE` ends it. Source pages, entry pages, page
tables and the control page all come from `safe_page_allocate`, which never returns a page inside a destination range
(pages offered there are set aside and freed when the load ends, Linux's `kimage_alloc_page`). The final copy can
therefore overwrite anything else, including the running kernel. Destination checks scan at most 16 segments.

Each image also gets:
- a **control page**: the code of `kexec_relocate.asm` at its start and the stack at its end;
- an **identity page map**: 2 MiB pages over [0, max(highest memory map entry, 4 GiB, highest destination)), rounded up
  to 1 GiB. Its kernel half is copied from the kernel page map just before the jump, so the code that switches to it
  keeps running.

### reboot

`reboot(magic1, magic2, cmd, arg)` (syscall 169) needs uid 0 (`EPERM`) and `LINUX_REBOOT_MAGIC1` with one of the four
`MAGIC2` values (`EINVAL`).

| Command | Action |
|---------|--------|
| `RESTART`, `RESTART2` | sync every filesystem, `reboot: Restarting system` (with the `RESTART2` command string), reset |
| `HALT` | sync, `reboot: System halted`, halt this CPU |
| `POWER_OFF` | sync, `reboot: Power down`, EFI `ResetSystem` shutdown, else ACPI S5, else halt |
| `CAD_ON`, `CAD_OFF` | accepted; Ctrl+Alt+Del is not routed to init yet |
| `KEXEC` | `EINVAL` without a loaded image, else boot it (below) |
| anything else, `SW_SUSPEND` | `EINVAL` (no hibernation) |

The orderly shutdown sequence (SIGTERM to processes, unmount, driver shutdown hooks) is PWR-2.

### Entering the new image

`kexec_reboot` prints `kexec_core: Starting new kernel`, disables interrupts, stops the other CPUs (as in a panic),
clears bus mastering on every PCI device (Linux clears it in `pci_device_shutdown` during kexec), loads the image's
page map and calls the control page at its identity address. `kexec_relocate.asm`, like `relocate_kernel_64.S`:

1. switches to the control-page stack, loads its own GDT (64-bit code at 0x10, data at 0x18, Linux's
   `__KERNEL_CS`/`__KERNEL_DS`) and an empty IDT, so a fault from here on resets the machine instead of entering the
   old kernel;
2. keeps only PAE and LA57 in CR4 (SMEP, SMAP, PGE off), clears WP, AM, TS and EM in CR0;
3. walks the entry list and copies each source page to its destination with `rep movsq`;
4. reloads CR3, clears every general register and returns into the entry point.

The image starts in 64-bit mode on the identity map with interrupts off and a stack in the control page: the state
Linux's purgatory (kexec-tools) expects.

## Tests

Smoke step 18 ([testing.md](testing.md)) boots `ocarina-crash-test.iso` (`panic=-1`) twice per firmware: BIOS with
ramoops and 2 CPUs, UEFI with a writable copy of `OVMF_VARS_4M.fd` and 2 CPUs. The test program panics through sysrq,
reads and removes the record after the reboot, checks the errno table above, then loads a 23-byte payload at 16 MiB
and reboots into it; the payload writes `OCARINA-KEXEC-OK` to COM1.

## What is left

- **kexec into OcarinaOs itself** (fast reboot): our kernel is booted by Limine and needs its responses (memory map,
  HHDM, framebuffer, RSDP, EFI system table, MP, modules). That needs a Limine-protocol purgatory and
  `kexec_file_load` (syscall 320, `ENOSYS` today). A Linux bzImage loaded by kexec-tools should start through its own
  purgatory, but that is untested. Ticket GAP-9.
- **Crash kernel**: `crashkernel=` reservation, `KEXEC_ON_CRASH` images loaded straight into it, the panic jumping into
  it, and `/proc/vmcore` in the crash kernel. Ticket GAP-9.
- **ACPI ERST** as a third pstore backend, and the `console`, `ftrace` and `pmsg` record types: REL-5.
- **Livepatch** (LTS, Business edition): ticket GAP-10.
- `/sys/kernel/kexec_loaded` and the other kexec sysfs files.
