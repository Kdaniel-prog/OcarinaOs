# Testing

**Run `make test` at the end of every task.** A task is not done until it prints `ALL TESTS PASSED`.
The script is `tools/test/smoke_test.sh`. It takes about 3 minutes and leaves no files in the repository (it uses `mktemp` + `trap`; step 6 caches downloaded packages in `~/.cache/ocarina-os`).

From Windows:
```bash
wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make test"
```

## What it checks
| Step | Check | Proves |
|------|-------|--------|
| 1. Build | `make clean && make && make iso` succeeds | everything compiles and links |
| 1. Build | warning count ≤ `WARNING_LIMIT` | no new warnings, which often point to dead code |
| 2. BIOS boot (QEMU `pc`, e1000) | `All subsystems ready` | kernel init |
| | `Hello from Linux/Windows/macOS userspace!` | all three personalities run user programs |
| | `[DHCP] IP=` | Ethernet driver + TCP/IP stack + scheduler fairness |
| | `[comp] listening`, `[setup] framebuffer mapped` | userspace compositor + GUI client |
| | no `[EXCEPTION]` / `PANIC` | no CPU fault |
| 3. UEFI boot (QEMU `q35`, OVMF, virtio-vga) | `[VGPU] VirtIO-GPU ready.`, compositor started, no exception | UEFI path + GPU driver |
| 4. Hardware boot (QEMU `q35`, 4 CPUs, xHCI + USB keyboard/mouse, NVMe, AHCI, virtio-blk, virtio-net, RTL8139, e1000e, Intel HDA) | boots, no exception, plus one line per driver | each driver finds and initializes its device. Every test disk starts with `OCARINA-TEST-DISK-<nvme\|sata\|virtio>`, so storage drivers can prove a real sector read |
| 6. Linux ABI + filesystems (QEMU `pc`, ext4 disk on IDE 0, FAT32 disk on IDE 1) | `OCARINA-ABI-{THREADS,PROCESS,SIGNALS,EVENTS,MEMORY,TIME}-OK`, `OCARINA-EXT4-SYMLINK-OK`, `OCARINA-FAT32-READ-OK`, `OCARINA-FAT-WRITE-OK`, `OCARINA-BUSYBOX-OK`, no exception | Linux ABI with real glibc and busybox binaries, ext4 read, FAT32 read and write. `tools/test/make_linux_disks.sh` builds the disks in the temp directory: it downloads `busybox-static`, `dosfstools` and `mtools` with `apt-get download` (cached in `~/.cache/ocarina-os/packages`), builds `tools/test/linux_abi_test.c` with `gcc -static`, and runs `mkfs.ext4 -d`. The disk holds `ocarina-autostart`, which the kernel runs at boot (see [filesystems.md](filesystems.md)). No binaries are committed. |

## Rules
- Keep the suite **small**. Add a check only when a new subsystem reaches "works". Use one `expect_line` per milestone.
- `WARNING_LIMIT` is a ratchet: when you fix warnings, lower it to the new count. Never raise it.
- When a test fails, fix the code, not the test. Change a test only when a log message changed on purpose.
