# Diagnostics: kernel panics and fatal faults

Code: `kernel/core/panic.c` (panics, fatal user faults, sysrq), `kernel/core/kernel_symbols.c` (function names),
`tools/link_kernel.sh` (symbol table), `hal/cpu/nmi.c` and `nmi_entry` in `hal/cpu/irq.asm` (NMI),
`kernel/lib/format.c` (printf-style formatting).

## Kernel panic
There is one entry point for a fatal kernel error: `kernel_panic(format, ...)`, and `kernel_panic_exception(frame,
fault_address)` for a CPU exception nobody handled. Every former ad hoc `for (;;) hlt` fatal path (no memory map, no
MADT, no page-table memory, the MMIO window, the page frame table, heap corruption in debug builds, the Linux shim's
`panic()` and `BUG()`) calls it. The sequence:
1. Interrupts off. The first CPU to panic claims it with a compare-and-swap. A second CPU that panics at the same
   time stops; a panic inside the panic (a nested fault, for example in the backtrace) prints one line and stops.
2. An NMI to every other CPU (`local_apic_send_nmi_to_others`): their NMI handler sees the panic and halts them with
   interrupts off, so nothing keeps drawing or logging.
3. The panic console takes over: polled serial output that takes no lock (`serial_panic_write`), and the framebuffer
   text console forced on (`fb_console_takeover`: hooks dropped, screen cleared to dark red `0x2B0000`, white text).
   Laptops have no serial port, so the screen is the main output on real hardware.
4. The report, then the CPU halts for good:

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
A ring-3 fault that no personality handles ends only the faulting thread (`user_fault_terminate`): the Linux
personality turns faults into signals itself; a Windows or macOS process gets one log line and `thread_exit()`:

```
[fault] Windows process 4 killed: #PF Page Fault at rip 40021f, address 0
```

`wintest.exe` writes to address 0 after its hello message to prove it in every boot. In the Linux personality a
kernel-mode fault below 4 KiB is a kernel NULL dereference and panics; other kernel-mode faults on user addresses still
kill the process until the SEC-2 user-copy helpers are everywhere.

## NMI
Vector 2 has its own entry (`nmi_entry`): an NMI can arrive between `swapgs` and the stack switch of a kernel entry,
so it reads `MSR_GS_BASE` to decide whether to `swapgs` (kernel per-CPU blocks are higher-half addresses), never takes
the kernel lock and returns with `IRETQ`, not through `trap_return`. `nmi_dispatch()` stops the CPU when a panic is in
progress and otherwise logs `[NMI] unknown NMI`. NMIs never become signals.

## sysrq
`/proc/sysrq-trigger` takes the first byte written, like Linux. Only `c` is implemented: it writes to address 0 in
kernel mode, which must end in a panic with a call trace. Step 15 of `make test` uses it.

## Limits
- With virtio-gpu (UEFI test boots) the panic text goes to the firmware framebuffer, which is no longer scanned out,
  so only serial shows it there. A polled virtio-gpu flush for the panic path is still missing.
- `panic=N` reboots after a panic ([boot.md](boot.md)); there is no persistent crash log yet (REL-5).
