# Testing

**Run `make test` at the end of every task.** A task is not done until it prints `ALL TESTS PASSED`.
The script is `tools/test/smoke_test.sh` (helpers in `tools/test/boot_helpers.sh`). The build runs with `make -j`, then every QEMU boot runs in parallel and stops as soon as its last expected line appears, so the suite takes about 50 seconds. It leaves no files behind (it uses `mktemp` + `trap`). Step 6 caches downloaded packages in `~/.cache/ocarina-os`.

From Windows:
```bash
wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make test"
```

## What it checks
| Step | Check | Proves |
|------|-------|--------|
| 1. Build | `make clean && make -j && make iso` succeeds, plus the Linux compatibility ISO when fetched | everything compiles and links |
| 1. Build | warning count ≤ `WARNING_LIMIT` | no new warnings, which often point to dead code |
| 2. BIOS boot (QEMU `pc`, e1000) | `All subsystems ready` | kernel init |
| | `Hello from Linux/Windows/macOS userspace!` | all three personalities run user programs |
| | `[DHCP] IP=` | Ethernet driver + TCP/IP stack + scheduler fairness |
| | `[comp] listening`, `[setup] framebuffer mapped` | userspace compositor + GUI client |
| | no `[EXCEPTION]` / `PANIC` | no CPU fault |
| 3. UEFI boot (QEMU `q35`, OVMF, virtio-vga) | `[VGPU] VirtIO-GPU ready.`, compositor started, no exception | UEFI path + GPU driver |
| 4. Hardware boot (QEMU `q35`, 4 CPUs, xHCI + USB keyboard/mouse, NVMe, AHCI, virtio-blk, virtio-net, RTL8139, e1000e, Intel HDA) | boots, no exception, `[TIMER] tickless`, plus one line per driver | each driver finds and initializes its device. Every test disk starts with `OCARINA-TEST-DISK-<nvme\|sata\|virtio>`, so storage drivers can prove a real sector read |
| 5. 3D graphics | step 3 log: DRM nodes, `drm_test` KMS scanout + page-flip event. Extra boot on `virtio-vga-gl` (`-display sdl,gl=on`, `SDL_VIDEODRIVER=offscreen`): `[VGPU] virgl 3D enabled`, `[DRM] 3D context 1 created`, fenced execbuffer + 3D transfer | DRM/KMS ABI and virgl commands ([drivers/graphics.md](drivers/graphics.md)). Prints `SKIP` (not a failure) when the host QEMU has no OpenGL |
| 6. Linux ABI + filesystems (QEMU `pc`, ext4 disk on IDE 0, FAT32 disk on IDE 1) | `OCARINA-ABI-{THREADS,PROCESS,SIGNALS,EVENTS,MEMORY,COW,TIME}-OK`, `OCARINA-EXT4-SYMLINK-OK`, `OCARINA-FAT32-READ-OK`, `OCARINA-FAT-WRITE-OK`, `OCARINA-BUSYBOX-OK`, no exception | Linux ABI with real glibc and busybox binaries, ext4 read, FAT32 read and write. `tools/test/make_linux_disks.sh` builds the disks in the temp directory: it downloads `busybox-static`, `dosfstools` and `mtools` with `apt-get download` (cached in `~/.cache/ocarina-os/packages`), builds `tools/test/linux_abi_test.c` with `gcc -static`, and runs `mkfs.ext4 -d`. The disk holds `ocarina-autostart`, which the kernel runs at boot (see [filesystems.md](filesystems.md)). No binaries are committed. |
| 7. Linux driver compatibility (QEMU `q35`, virtio-rng) | upstream Linux 6.18 virtio-pci + virtio-rng build against the shim, bind, read random bytes; no exception | the Linux driver shim works ([details](drivers/linux-driver-compatibility.md)). Runs only after `make linux-compatibility-fetch`, otherwise prints `SKIP`. Upstream warnings are not counted by `WARNING_LIMIT` |
| 9. Memory leaks (QEMU `pc`, virtio-vga, ext4 disk on IDE 0) | `OCARINA-LEAK-TEST-OK`, no exception | `tools/test/memory_leak_test.c` (built by `tools/test/make_memory_disk.sh`, run as the disk's `ocarina-autostart`) repeats 200 iterations of fork/exec/exit, threads, pipes, socketpairs with `SCM_RIGHTS`, mmap/munmap, memfd, open/close and DRM dumb buffers (create, map, export, close). After warm-up, `MemAvailable` (`/proc/meminfo`) and the heap total (`/proc/memory_tags`) must return to their baseline within a small tolerance, in one of three rounds. Details in [memory.md](memory.md) |
| 10. Scheduler + SMP + timers (QEMU `q35`, 4 CPUs, ext4 disk on AHCI port 0) | `[SMP] 4 CPUs online`, `[SCHED] self-test: interrupt flag kept per thread`, `OCARINA-SCHED-{PARALLEL,AFFINITY,NICE,SLEEP,REALTIME}-OK`, no exception | threads run on several CPUs at once (more than 1.5 CPUs of work, `sched_getcpu`), affinity pins a thread and rejects an offline mask, nice 0 gets at least 3x the CPU of nice 10 on one CPU, `nanosleep(1 ms)` never wakes early and its median is under 2 ms, `CLOCK_REALTIME` is a 2025-2100 date, no interrupt flag leaks across context switches. `tools/test/make_scheduler_disk.sh` builds `tools/test/scheduler_test.c` with `gcc -static` as the disk's `ocarina-autostart` while the kernel compiles. The step prints the measured numbers ([scheduler.md](scheduler.md)) |
| 11. Interrupt-driven drivers, USB, ALSA (QEMU `q35`, 2 CPUs, xHCI + `usb-storage` + `usb-tablet`, NVMe, AHCI, virtio-blk, virtio-net, RTL8139, e1000e, Intel HDA; a second boot with `virtio-sound-pci`) | `[PCI] ... interrupt: MSI-X/MSI/INTx` per device, the HID parser self-test, `[USB-storage] sector 0: OCARINA-TEST-DISK-usb` and `sector 1 write verified`, the tablet's evdev line with both absolute axes, `[ALSA] card 0: HDA Intel`, the `alsa_test` control, playback and timer lines and `[alsa-test] all checks passed`, `pcmC0D0p: stopped after N period interrupts` with N > 0, then `[USB-storage] sdb removed` and `[evdev] /dev/input/event2 removed`, no exception. virtio-snd boot: its MSI-X line, `[ALSA] card 0: VirtIO SoundCard`, the period interrupts and `all checks passed` | every PCI driver takes an interrupt instead of polling ([drivers/platform.md](drivers/platform.md)); USB mass storage reads and writes through `kernel/block`; report-protocol HID gets its own evdev node ([drivers/input.md](drivers/input.md)); the ALSA ABI works with raw ioctls on both audio drivers, driven by period interrupts ([drivers/audio.md](drivers/audio.md)). Once `alsa_test` passes, `unplug_when_ready` sends QMP `device_del` for the USB disk and tablet, and the hot-unplug lines must follow. The virtio-snd boot prints `SKIP` when the host QEMU lacks the device |

## Rules
- Keep the suite **small**. Add a check only when a new subsystem reaches "works". Use one `expect_line` per milestone.
- `WARNING_LIMIT` is 0: the build must stay free of warnings. Every NASM file linked into an ELF ends with `section .note.GNU-stack noalloc noexec nowrite progbits`.
- When a test fails, fix the code, not the test. Change a test only when a log message changed on purpose.
