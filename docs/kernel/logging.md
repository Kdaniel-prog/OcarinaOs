# Diagnostics: kernel log, console, panics and fatal faults

Code: `kernel/core/log/log.c` (kernel log ring and console sinks), `kernel/hal/platform/serial.c` (COM1), `kernel/core/log/console.c`
(system console of user programs), `kernel/compatibility/linux/system/log/kmsg.c` (`/dev/kmsg`, `syslog(2)`), `kernel/core/panic/panic.c` (panics,
fatal user faults, sysrq), `kernel/core/panic/kernel_symbols.c` (function names), `tools/link_kernel.sh` (symbol table),
`kernel/hal/cpu/interrupts/nmi.c` and `nmi_entry` in `kernel/arch/x86_64/irq.asm` (NMI), `kernel/lib/text/format.c` (printf-style formatting).

## Kernel log
Every kernel message is a record in one 128 KiB ring (`LOG_BUFFER_SIZE`, Linux's default size): sequence number,
nanoseconds since boot, level and facility (the Linux `<N>` priority, `facility << 3 | level`), CPU and up to 1024 bytes
of text. When the ring is full the oldest records are dropped; a reader that falls behind skips to the oldest one.
- `log_write(priority, format, ...)` and `log_store(priority, text, length)` store one message.
- `serial_puts`, `serial_putc` and the `serial_put_*` helpers are a character stream at `LOG_INFO`: `log_puts`
  assembles it per CPU (256 bytes) into one record per line. The Linux shim's `printk` uses the same stream with the
  `KERN_*` level of the line (no level means warning, `KERN_CONT` continues the line, Linux's rules).
- The NMI handler and the panic path use `log_store_from_nmi`: it only tries the log lock and drops the message when
  the lock is busy, so an NMI that interrupts a log writer never deadlocks.

### Consoles
- **Serial** (COM1, 115200 baud 8N1): `log_store` moves every record below the console level into a 4 KiB transmit
  ring right away (`serial_try_write_line`, text plus CRLF, no timestamp). The ring drains on transmit-empty
  interrupts (IRQ 4, routed right after the IO-APIC); when the ring drains, the interrupt handler moves the next
  records in. Nothing polls the UART outside a panic: messages written before IRQ 4 is routed wait in the rings. A
  loopback test at boot finds a missing UART (most laptops), and then the console only drops its bytes.
- **Screen**: only in the recovery entry (see below). Drawing is slow, so `log_store` asks the kernel services
  thread (`KERNEL_SERVICE_LOG_SCREEN`) to draw new records there.
- The console level is 8 (every message, OcarinaOs is in development); `loglevel=N` on the kernel command line or
  `syslog(2)` actions 6, 7 and 8 change it, and then only records with a level below N reach the consoles. The ring
  keeps every record.

### /dev/kmsg and syslog(2)
- `/dev/kmsg` (character device 1:11): every open file has its own reader, starting at the oldest record. A read
  returns one record in the Linux format `6,42,1234567,-;text\n` (priority, sequence, microseconds, flags; bytes
  outside printable ASCII become `\xNN`), `EINVAL` if it does not fit, `EPIPE` once when records were overwritten,
  and blocks (or `EAGAIN` with `O_NONBLOCK`) at the end. `poll` reports `POLLIN` when a record waits. A write stores
  one record: `<N>` gives the priority (facility user unless N names one), otherwise level 4, facility user.
- `syslog(2)` (syscall 103, `klogctl`, used by `busybox dmesg`): lines `<6>[    1.234567] text\n`. Actions 2 (read
  and consume, blocks), 3 (the newest lines that fit, from the clear position), 4 (3, then clear), 5 (clear), 6, 7
  and 8 (console level), 9 (unread bytes) and 10 (ring size); 0 and 1 do nothing.
- Readers that wait set a flag; the next record wakes `log_wait_queue` through the kernel services thread
  (`linux_wait_queue_wake_deferred`), so writers never touch Linux wait queues themselves.

## System console
Linux file descriptors 0-2, `/dev/serial`, NT `NtWriteFile` on the standard handles and Mach/BSD `write(1)` go to
`console_write`: the serial transmit ring (the writer sleeps while it is full) and, in recovery, the screen. User
output is not kernel log, so `dmesg` does not show it, as on Linux. Standard input is at end of file, as from
`/dev/null`, until the recovery console attaches the keyboard; then reads block, raw (no echo and no line editing:
the shell does both), and `poll` reports typed bytes. The console answers `TCGETS`, `TIOCGWINSZ` and the foreground
process group; with no session tracking, the asking group is in the foreground until a shell sets one.

### Recovery console
With the `recovery` command line word ([boot.md](boot.md)) `console_attach_screen_and_keyboard()` takes over the
framebuffer text console (`fb_console_takeover`), routes the PS/2 and USB keyboard characters (arrows as VT100
`ESC [ A`-`D`) and the serial receive interrupt into a 256-byte input ring, and turns on the screen sink of the
kernel log. The screen drops control sequences (busybox line editing sends them), so the text console needs no cursor
addressing.

## Kernel panic
There is one entry point for a fatal kernel error: `kernel_panic(format, ...)`, and `kernel_panic_exception(frame,
fault_address)` for a CPU exception nobody handled. Every former ad hoc `for (;;) hlt` fatal path (no memory map, no
MADT, no page-table memory, the MMIO window, the page frame table, heap corruption in debug builds, the Linux shim's
`panic()` and `BUG()`) calls it. The sequence:
1. Interrupts off. The first CPU to panic claims it with a compare-and-swap. A second CPU that panics at the same
   time stops; a panic inside the panic (a nested fault, for example in the backtrace) prints one line and stops.
2. `smp_stop_other_cpus()` sends an NMI to every other CPU: their NMI handler parks them with interrupts off, so
   nothing keeps drawing or logging (the same stop `kexec` uses).
3. `log_panic_flush()` sends what the serial transmit ring holds and every console record not shown yet, polled and
   without the log lock, so the messages before the crash reach the serial port.
   Power-off (before ACPI S5), the final halt and `kexec` call it too, so their last lines are not lost with the CPU.
4. The panic console takes over: polled serial output that takes no lock (`serial_panic_write`), and the framebuffer
   text console forced on (`fb_console_takeover`: hooks dropped, screen cleared to dark red `0x2B0000`, white text).
   Laptops have no serial port, so the screen is the main output on real hardware. Every report line also goes into
   the kernel log at level 0 (`log_store_from_nmi`), so a crash dump of the ring holds the report.
5. The report; then `pstore_dump_panic()` saves the kernel log ([crash-capture.md](crash-capture.md)); then the CPU
   reboots after `panic=N` seconds (`panic=-1` at once) or halts for good:

```
[PANIC] Kernel panic - not syncing: Fatal exception #PF Page Fault: kernel NULL pointer dereference, address 0000000000000000
CPU: 0 PID: 4 TID: 4 (Linux)
RIP: 0008:ffffffff800023a0 sysrq_handle+0x30/0x40
RSP: 0010:ffff80001e833ea0 RFLAGS: 00010246 ERROR: 0002
RAX: ... (all general registers)
CR0: 0000000080010011 CR2: 0000000000000000 CR3: 0000000000058000 CR4: 0000000000000620
Call trace:
 [<ffffffff800023a0>] sysrq_handle+0x30/0x40
 [<ffffffff8003a2c8>] sysrq_trigger_write+0x28/0x40
 [<ffffffff80037da0>] vfs_write+0x30/0x80
 ...
---[ end Kernel panic - not syncing: ... ]---
```

`kernel_panic()` without a trap frame prints the control registers and a call trace that starts at its caller.

### Call trace
The kernel and the Linux shim are built with `-fno-omit-frame-pointer`, so every function frame starts with the
caller's frame pointer and the return address. The walk starts at the trap frame's RIP and RBP and follows the chain
while each frame pointer is a kernel address, 8-byte aligned, higher than the last one and inside the current thread's
16 KiB kernel stack (64 KiB above the first frame for the boot and AP stacks), for at most 32 frames. A trap from user
mode prints no kernel trace.

### Symbol table
`tools/link_kernel.sh` links the kernel twice: the first pass gives the function addresses (`nm -n`, types `t T w W`),
the second pass adds a generated NASM object with the sorted table at the end of `.rodata`, so no function moves (the
script regenerates the table from the final image and fails the build if anything differs). The table holds 32-bit
offsets from the first function plus a sentinel at the end of `.text`, 32-bit offsets into a name blob, and the names:
about 1,700 functions and 42 KiB for the default kernel, 4,400 and 125 KiB for the Linux compatibility kernel. `kernel_symbols_lookup()` is a binary search, O(log n). The
symbols are weak references, so the first pass links without a table. Both the default kernel and the Linux
compatibility kernel (`upstream.mk`) use the script.

## Faults in user mode
A ring-3 fault that no personality handles ends only the faulting process (`user_fault_terminate`): the Linux
personality turns faults into signals itself; a Windows or macOS process gets one log line and
`process_exit_current(PROCESS_EXIT_STATUS_FAULT)`:

```
[fault] Windows process 4 killed: #PF Page Fault at rip 40021f, address 0
```

`wintest.exe` writes to address 0 after its security checks to prove it in every boot. A kernel-mode fault is a
panic unless it is demand paging inside a user-copy helper or the helper's exception-table fixup returns `-EFAULT`
([kernel-hardening.md](kernel-hardening.md)).

## NMI
Vector 2 has its own entry (`nmi_entry`): an NMI can arrive between `swapgs` and the stack switch of a kernel entry,
so it reads `MSR_GS_BASE` to decide whether to `swapgs` (kernel per-CPU blocks are higher-half addresses), never takes
the kernel lock and returns with `IRETQ`, not through `trap_return`. `nmi_dispatch()` parks the CPU when `smp_stop_requested()` (panic or kexec) and otherwise logs `[NMI] unknown NMI` with `log_store_from_nmi`. NMIs never become signals. NMI, `#DF`
and `#MC` run on their own IST stacks ([kernel-hardening.md](kernel-hardening.md#kernel-stacks-sec-7)); `#DF` and `#MC` always panic.

## Machine check
`machine_check_initialize()` (`kernel/hal/cpu/interrupts/machine_check.c`, called by `cpu_initialize_current` on every CPU) reads `MCG_CAP`,
enables every error-reporting bank (`MCi_CTL` all ones), logs and clears the errors an earlier boot or the firmware left
in the banks (`[MCE] CPU n bank b: earlier error, status ... address ... misc ...`) and sets `CR4.MCE`; the bootstrap CPU
logs `[MCE] N banks, machine-check exception on`. Without it a machine check shuts the CPU down silently. `#MC` (vector
18) runs on its own IST stack and is always fatal: `kernel_panic_exception` prints the registers, `MCG_STATUS` and every
bank whose `MCi_STATUS` is valid (`[MCE] bank b: status ... address ... misc ...`), then the usual panic sequence follows
(pstore dump, `panic=N`). Not done: CMCI and polling for corrected errors, error decoding, and recovery from an
uncorrected error in user mode (the whole machine panics, which is also what Linux does when the error is in kernel
context or `MCG_STATUS.RIPV` is clear).

## sysrq
`/proc/sysrq-trigger` takes the first byte written, like Linux. Only `c` is implemented: it writes to address 0 in
kernel mode, which must end in a panic with a call trace. Step 19 of `make test` uses it; step 18 reads the same panic back from pstore.

## Limits
- With virtio-gpu (UEFI test boots) the panic text goes to the firmware framebuffer, which is no longer scanned out,
  so only serial shows it there. A polled virtio-gpu flush for the panic path is still missing.
- `panic=N` reboots after a panic ([boot.md](boot.md)); `pstore_dump_panic` saves the log ring ([crash-capture.md](crash-capture.md)).
- The screen console has no scrollback and no cursor addressing; full-screen programs (`vi`) do not work on it.
