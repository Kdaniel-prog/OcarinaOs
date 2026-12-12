# Testing

**Run `make test` at the end of every task.** A task is not done until it prints `ALL TESTS PASSED`.
The script is `tools/test/smoke_test.sh` (helpers in `tools/test/boot_helpers.sh`). The build runs with `make -j`, then every QEMU boot runs in parallel and stops as soon as its last expected line appears, so the suite takes about 35 seconds. It leaves no files behind (it uses `mktemp` + `trap`). Step 6 caches downloaded packages in `~/.cache/ocarina-os`.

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
| 4. Hardware boot (QEMU `q35`, 4 CPUs, xHCI + USB keyboard/mouse, NVMe, AHCI, virtio-blk, virtio-net, RTL8139, e1000e, Intel HDA) | boots, no exception, plus one line per driver | each driver finds and initializes its device. Every test disk starts with `OCARINA-TEST-DISK-<nvme\|sata\|virtio>`, so storage drivers can prove a real sector read |
| 5. 3D graphics | step 3 log: DRM nodes, `drm_test` KMS scanout + page-flip event. Extra boot on `virtio-vga-gl` (`-display sdl,gl=on`, `SDL_VIDEODRIVER=offscreen`): `[VGPU] virgl 3D enabled`, `[DRM] 3D context 1 created`, fenced execbuffer + 3D transfer | DRM/KMS ABI and virgl commands ([drivers/graphics.md](drivers/graphics.md)). Prints `SKIP` (not a failure) when the host QEMU has no OpenGL |
| 6. Linux ABI + filesystems (QEMU `pc`, ext4 disk on IDE 0, FAT32 disk on IDE 1) | `OCARINA-ABI-{THREADS,PROCESS,SIGNALS,EVENTS,MEMORY,COW,TIME}-OK`, `OCARINA-EXT4-SYMLINK-OK`, `OCARINA-FAT32-READ-OK`, `OCARINA-FAT-WRITE-OK`, `OCARINA-BUSYBOX-OK`, no exception | Linux ABI with real glibc and busybox binaries, ext4 read, FAT32 read and write. `tools/test/make_linux_disks.sh` builds the disks in the temp directory: it downloads `busybox-static`, `dosfstools` and `mtools` with `apt-get download` (cached in `~/.cache/ocarina-os/packages`), builds `tools/test/linux_abi_test.c` with `gcc -static`, and runs `mkfs.ext4 -d`. The disk holds `ocarina-autostart`, which the kernel runs at boot (see [filesystems.md](filesystems.md)). No binaries are committed. |
| 7. Linux driver compatibility (QEMU `q35`, virtio-rng) | upstream Linux 6.12 virtio-pci + virtio-rng build against the shim, bind, read random bytes; no exception | the Linux driver shim works ([details](drivers/linux-driver-compatibility.md)). Runs only after `make linux-compatibility-fetch`, otherwise prints `SKIP`. Upstream warnings are not counted by `WARNING_LIMIT` |
| 9. Memory leaks (QEMU `pc`, virtio-vga, ext4 disk on IDE 0) | `OCARINA-LEAK-TEST-OK`, no exception | `tools/test/memory_leak_test.c` (built by `tools/test/make_memory_disk.sh`, run as the disk's `ocarina-autostart`) repeats 200 iterations of fork/exec/exit, threads, pipes, socketpairs with `SCM_RIGHTS`, mmap/munmap, memfd, open/close and DRM dumb buffers (create, map, export, close). After warm-up, `MemAvailable` (`/proc/meminfo`) and the heap total (`/proc/memory_tags`) must return to their baseline within a small tolerance, in one of three rounds. Details in [memory.md](memory.md) |

## Rules
- Keep the suite **small**. Add a check only when a new subsystem reaches "works". Use one `expect_line` per milestone.
- `WARNING_LIMIT` is 0: the build must stay free of warnings. Every NASM file linked into an ELF ends with `section .note.GNU-stack noalloc noexec nowrite progbits`.
- When a test fails, fix the code, not the test. Change a test only when a log message changed on purpose.
