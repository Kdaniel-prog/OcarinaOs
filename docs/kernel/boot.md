# Boot: Limine entries and the kernel command line

Code: `distribution/boot/limine.conf` (entries), `kernel/core/boot_parameters.c` (parser), `kmain` in `kernel/core/main.c` (what
each parameter changes), `distribution/desktop/splash/` (the boot splash).

## Boot entries
Limine shows a menu for 3 seconds, then boots the first entry.

| Entry | Command line | Use |
|-------|--------------|-----|
| `OcarinaOs` | (none) | Normal boot: test programs, then the Wayland compositor (the new setup wizard follows, [compositor.md](../desktop/compositor.md)) |
| `OcarinaOs (safe mode)` | `nosmp nomodeset noshim` | One CPU, the firmware framebuffer, no Linux drivers: for a machine where a driver or an application processor hangs the boot |
| `OcarinaOs (recovery)` | `recovery nomodeset` | A busybox shell on the screen and the serial port, typed into with the keyboard: to repair a system whose desktop does not start |

The normal and safe mode entries load the same modules; module order matters (see the layout table in `CLAUDE.md`).
The recovery entry loads only the kernel and busybox (module `sh`, so it is `/boot/sh`), which saves the 2 MiB of
busybox in the other boots. `make iso` takes the static busybox from Ubuntu's `busybox-static` package
(`tools/fetch_busybox.sh`, cached in `~/.cache/ocarina-os/packages`). The kernel starts userspace as soon as the drivers
are up: there is no countdown, no kernel-drawn menu and no boot thread left running.

## Boot splash
The kernel draws nothing on the screen. The splash is a userspace service (`distribution/boot/services/splash`,
`progress=yes`) that init starts before every other service ([init.md](init.md#boot-splash)). It maps `/dev/fb0`
through the Linux fbdev ioctls (`FBIOGET_VSCREENINFO`, `FBIOGET_FSCREENINFO`), then draws the official logo tile, a
blue-to-purple progress bar and the current step in 32 px Inter; screens 2000 px high or more get everything twice as
large. It logs `[splash] logo and progress bar drawn`. Init sends it one line per started service
(`<percent> <description>`) on its standard input; when everything that does not need the screen has started, init
sends `100` and closes the pipe, the splash logs `[splash] boot progress finished` and exits, and only then does the
compositor (`display=yes`) start. A splash still running 2 s later is killed. The splash covers the userspace part of
the boot only: until init starts, the screen shows what the bootloader left there.

The program has no libc (about 150 KiB). Its pictures are in the generated `splash_assets.h`:
`python tools/make_splash_assets.py Inter-Medium.ttf` (Pillow; the TTF from the [Inter release](https://github.com/rsms/inter/releases))
crops the tile and its glow from `docs/design/ocarina-logo-source.png`, fades the edge into the background colour,
scales it to 320 px with a 256-colour palette, and rasterizes the printable ASCII glyphs of Inter Medium at 32 px.

## Recovery
`recovery` starts no test programs and no desktop. The kernel attaches the system console to the screen and the
keyboard ([logging.md](logging.md#recovery-console)), prints `[OcarinaOs] Starting /boot/sh` and starts the shell
given by `init=`, or `/boot/sh`. busybox runs its applets (`ls`, `cat`, `mount`, ...) by executing itself through
`/proc/self/exe`. `nomodeset` keeps the firmware framebuffer, which the text console draws on (with virtio-gpu the
firmware framebuffer is no longer shown). Disks are mounted at `/mnt/<device>` as in every boot.

## Kernel command line
Limine passes the entry's `cmdline:` through the kernel file request (`limine_kernel_file_request`). The kernel copies
it into a 512-byte buffer (the bootloader's copy lives in reclaimable memory), prints `[BOOT] command line: ...` and
parses space-separated words. Unknown words are logged (`[BOOT] unknown parameter ignored: ...`) and ignored, like
Linux does with unknown parameters.

| Parameter | Effect |
|-----------|--------|
| `tsc=reliable` | The TSC is the clock source even without the invariant-TSC bit (Linux `tsc=reliable`); for virtual machines whose TSC is steady but not reported invariant. Test step 10 boots with it so the vDSO reads the clock in user mode |
| `nosmp` | The application processors are not started; prints `[SMP] disabled by command line` |
| `nomodeset` | The virtio-gpu driver does not start, the firmware framebuffer stays; prints `[GPU] nomodeset: ...` |
| `noshim` | The Linux driver compatibility layer does not start; prints `[linux] driver compatibility layer disabled by command line` |
| `ocarina.drm=linux` | GPUs go to Linux's DRM core and drivers through the driver shim instead of `kernel/drm` (only on the Linux compatibility ISO, which also builds `ocarina-linux-graphics.iso` with it set); prints `[GPU] ocarina.drm=linux: ...` ([drivers/graphics.md](../drivers/graphics.md)) |
| `init=PATH` | Only this program starts (a Linux ELF or script in the ramfs, for example `/boot/hello`); no test programs, no desktop |
| `panic=N` | After a panic: reboot after N seconds (`N > 0`), at once (`N < 0`), or halt (`0`, the default), like Linux. The wait polls the clock because interrupts stay off; before the clock is calibrated the reboot is immediate |
| `loglevel=N` | Only kernel messages with a level below N reach the consoles (the default shows all); the kernel log keeps every message ([logging.md](logging.md#consoles)) |
| `root=DEVICE` | Logged only (`[BOOT] root=...`): the root file system stays the ramfs until the installer (INST-1) |
| `recovery` | A shell on the screen instead of the desktop (see Recovery above) |
| `ocarina.self_test=NAME` | Test boots only: `stack` corrupts a stack canary and overflows a kernel stack, `faults` makes NVMe and USB storage fail one command each ([testing.md](../testing.md)), `gpu` runs the GPU checks on every display adapter ([drivers/gpu-testing.md](../drivers/gpu-testing.md)) |

## Testing an entry
`make boot-entry-iso ENTRY=<n> OUTPUT=<image>` builds an ISO from the staged `iso/` tree whose `limine.conf` boots
entry n with no menu (`timeout: 0`, `default_entry: n`); run `make iso` first. Steps 19 and 20 of `make test` boot the safe
mode and the recovery entry this way (see [testing.md](../testing.md)). `make iso-<name>-self-test` builds the ISO whose
first entry has the command line `ocarina.self_test=<name>`; `make iso-gpu-self-test` adds it to the recovery entry too, so the GPU results show on the screen of a PC without a serial port.
