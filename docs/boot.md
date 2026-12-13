# Boot: Limine entries and the kernel command line

Code: `boot/limine.conf` (entries), `kernel/core/boot_parameters.c` (parser), `kmain` in `kernel/core/main.c` (what
each parameter changes), `kernel/boot/boot_flow.c` (the boot splash drawn while drivers start).

## Boot entries
Limine shows a menu for 3 seconds, then boots the first entry.

| Entry | Command line | Use |
|-------|--------------|-----|
| `OcarinaOs` | (none) | Normal boot: test programs, then the compositor and the setup wizard |
| `OcarinaOs (safe mode)` | `nosmp nomodeset noshim` | One CPU, the firmware framebuffer, no Linux drivers: for a machine where a driver or an application processor hangs the boot |

Every entry loads the same modules; module order matters (see the layout table in `CLAUDE.md`). The kernel starts
userspace as soon as the drivers are up: there is no countdown, no kernel-drawn menu and no boot thread left running.

## Kernel command line
Limine passes the entry's `cmdline:` through the kernel file request (`limine_kernel_file_request`). The kernel copies
it into a 512-byte buffer (the bootloader's copy lives in reclaimable memory), prints `[BOOT] command line: ...` and
parses space-separated words. Unknown words are logged (`[BOOT] unknown parameter ignored: ...`) and ignored, like
Linux does with unknown parameters.

| Parameter | Effect |
|-----------|--------|
| `nosmp` | The application processors are not started; prints `[SMP] disabled by command line` |
| `nomodeset` | The virtio-gpu driver does not start, the firmware framebuffer stays; prints `[GPU] nomodeset: ...` |
| `noshim` | The Linux driver compatibility layer does not start; prints `[linux] driver compatibility layer disabled by command line` |
| `init=PATH` | Only this program starts (a Linux ELF or script in the ramfs, for example `/boot/hello`); no test programs, no desktop |
| `panic=N` | After a panic: reboot after N seconds (`N > 0`), at once (`N < 0`), or halt (`0`, the default), like Linux. The wait polls the clock because interrupts stay off; before the clock is calibrated the reboot is immediate |
| `loglevel=N` | Parsed and kept in `boot_parameters.console_log_level` for the console log level (REL-2) |
| `root=DEVICE` | Logged only (`[BOOT] root=...`): the root file system stays the ramfs until the installer (INST-1) |
| `recovery` | Parsed; the recovery shell entry is still missing (BOOT-2) |

## Testing an entry
`make boot-entry-iso ENTRY=<n> OUTPUT=<image>` builds an ISO from the staged `iso/` tree whose `limine.conf` boots
entry n with no menu (`timeout: 0`, `default_entry: n`); run `make iso` first. Step 16 of `make test` boots the safe
mode entry this way (see [testing.md](testing.md)).
