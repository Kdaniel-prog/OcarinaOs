# OcarinaOs — instructions for Claude

## Goal
A modern x86_64 OS that runs **Windows games and Linux games**, with a **Windows 11-style desktop**
(centered taskbar, Start menu, File Explorer, icons, snap windows, dark theme).
macOS (Mach-O) support exists but is low priority.
It must stay **light on RAM and CPU, the way Linux is**.

Architecture: [docs/architecture.md](docs/architecture.md) (load the **`os-architecture` skill** before designing anything). UI: [docs/desktop/ui-design.md](docs/desktop/ui-design.md). Phases: [docs/roadmap.md](docs/roadmap.md). Open tickets: [docs/backlog.md](docs/backlog.md). Language choice: [docs/research/language-choice.md](docs/research/language-choice.md).

## Hard rules (owner, 2026-12-12)
**Order (owner, 2026-12-16): UI work runs now, next to the hardware phases H1–H7.** First a new userspace Wayland compositor and the setup wizard drawn like `docs/design/setup-*-mockup.png`, then the desktop shell like `docs/design/desktop-mockup.png`. The old compositor and setup are deleted once the new ones boot.
Load the **`clean-code` skill** before writing or reviewing code, and run its finish checklist before closing a task.
0. **No abbreviated names.** Use `buffer`, not `buf`. Use `keyboard_initialize`, not `init_kbd`. The only exceptions are
   hardware/spec acronyms (GDT, IRQ, PCI…) and external ABI names (`sys_mmap`, `NtCreateFile`). See the skill for the full list.
1. **No dead code.** Every function, variable, macro, file and asset must be used. If something is unused, delete it
   (git keeps the history). Treat `-Wunused-*` warnings as bugs.
2. **Comments:** at most a one-line comment in code. Put longer explanations in `docs/` and link to them from the code
   if needed (`/* see docs/vfs.md */`).
3. **Review `docs/` after every task**: update every doc the change touches, and remove docs that are out of date.
4. **Leave no garbage:** delete temp files, logs, screenshots, test images and scratch scripts before finishing.
   Put temporary files in the gitignored project folder `.tmp/` or in WSL `~`/`/tmp` (on drive B:), never on drive C:.
5. **Resource budget:** no busy-wait or spin-poll loops in the kernel or the compositor (block on wait queues, `hlt` when idle).
   Allocate lazily, share pages, keep static buffers small. Think about idle RAM and idle CPU use for every feature.
6. Everything in English: code, comments, kernel messages, docs, README. (The owner chats in Hungarian.)
7. Git commits: the owner's identity only, no `Co-Authored-By` or "Generated with" lines (see the `git-commits` skill).
8. **Look it up before solving it the hard way.** When a problem is hard (a hardware quirk, an ABI detail, a build error),
   search the web first (Stack Overflow, mailing lists, Linux/Mesa/Wine sources and bug trackers). Someone has usually hit it.
9. **UI (owner, 2026-12-12):** it must look like the mockups in `docs/design/`. Never draw icons yourself: use ready-made
   icon sets with a CC0 or MIT licence (Fluent UI System Icons first). Make it friendly for older users: large text and icons by default, and text read aloud.
   See [docs/desktop/ui-design.md](docs/desktop/ui-design.md).
10. **Credits:** every third-party component (code, fonts, icons, voices, binaries) gets a row in [CREDITS.md](CREDITS.md)
    with author, license and any required attribution. Keep it current.
11. **Algorithms and small functions (owner, 2026-12-13):** always use the best known algorithm and data structure
    (hash tables, trees, heaps instead of linear scans that can grow; `O(log n)`/`O(1)` where possible) and check it in
    every review. A function takes at most 4 parameters; more means split it or pass a struct. Use the automated checks
    (`make analyze`, UBSAN, fuzzers, leak test) and give small jobs to cheaper agent models. See the `clean-code` skill.
12. **Folders by topic (owner, 2026-12-18):** a folder holds one subsystem or topic, and every logical element in it
    (a protocol, a driver, a filesystem, a feature with its own files) gets its own subfolder, at every depth
    (`net/ipv4/{dhcp,icmp}/`, `drivers/network/intel/e1000e/`, `vfs/disk_filesystems/fat/`). Only the core of the topic
    stays at the folder top. Split a folder as soon as it mixes elements, not only past about 20 files; new files go
    into the folder of their element, never dumped at the top. Follow [docs/architecture.md](docs/architecture.md). Include a header from another folder by its path from
    `kernel/` (`#include "mm/heap/heap.h"`), one from the same folder by its name; never `../`. The kernel builds with `-Ikernel` only.

## Build & test (WSL2 Ubuntu, from Windows via `wsl.exe`)
**`make test` must print `ALL TESTS PASSED` at the end of every task** ([docs/testing.md](docs/testing.md)).
```bash
wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make test"   # build + BIOS boot + UEFI boot checks
wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make && make iso"
# headless smoke test (serial only)
wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && timeout 25 qemu-system-x86_64 -cdrom ocarina.iso -m 512M -serial stdio -display none -no-reboot"
make run        # BIOS + BGA, QEMU window
make run-uefi   # UEFI + virtio-vga (needs ovmf)
```
Toolchain: `x86_64-linux-gnu-gcc`, `x86_64-linux-gnu-ld`, `nasm -f elf64`, `xorriso`, host `gcc` with `libwayland-dev`, `wayland-protocols`, `libpixman-1-dev`, `libxkbcommon-dev`, `libfreetype-dev`, `libpng-dev`, `libjpeg-dev` and `g++` (the compositor and the UI toolkit; HarfBuzz and Inter are fetched by `tools/fetch_release.sh`), `qemu-system-x86_64` (QEMU 11.1 + virglrenderer 1.3 from source in `/usr/local` on the WSL2 host, for Venus; see docs/testing.md).
Skills: `/build`, `/test`, `/run`, `/status`, plus `clean-code` and `os-architecture` (loaded automatically by context).

A good boot prints `Hello from Linux userspace!` (and the Windows and macOS lines), then `[wayland] output <width>x<height> on /dev/fb0`
and `[wayland] listening on wayland-0`.

## Layout
| Path | What |
|------|------|
| `distribution/boot/limine.conf` | Limine config: normal, safe mode and recovery entries ([docs/kernel/boot.md](docs/kernel/boot.md)); module order matters (0 hello, 1 wintest, 2 mactest, then `lib:`/`ld:` glibc, Wayland and toolkit libraries, `/usr/bin/ocarina-compositor`, the keymap, icon pack, logo, font and `/usr/bin/ocarina-setup`, then `drm_test`, `alsa_test`, `uevent_test` and `splash`, found by name) |
| `kernel/hal/` | `cpu/` (GDT, MSRs, spinlocks; `smp/`: per-CPU data, SMP, TLB, CPU offline/online, real-mode trampoline; `power/`: idle, thermal throttle; `suspend/`: CPU state save and restore for S3; `interrupts/`: IDT, NMI, local APIC, machine check, exception table), `bus/` (PCI, virtio), `platform/` (firmware, IOAPIC, serial; `limine/`: boot requests; `acpi/` with `interpreter/`, `devices/` and `sleep/` (S3, wake GPEs, LPS0), `time/`: HPET, PIT, RTC, system timer; `cpu_power/`: frequency and thermal) |
| `kernel/drivers/` | `gpu/` (`framebuffer/`, `bga/`, `virtio/`, `self_test/`, GPU identification), `input/` (`ps2/`, `evdev/`), `usb/` (core and hubs; `host/` xHCI, `hid/`, `storage/`, `stream/`), `storage/` (`ata/`, `ahci/`, `nvme/`, `virtio/`), `audio/` (`hda/`, `virtio/`, `usb/` USB Audio Class, `alsa/` for `/dev/snd`), `camera/` (`uvc/`, `video4linux/` for `/dev/video*`), `network/` (`intel/{e1000,e1000e,igc}/`, `realtek/{r8169,rtl8139}/`, `virtio/`), `wifi/`, `i2c/` (`controllers/`, `hid/`). Support matrix: [docs/hardware.md](docs/hardware.md) |
| `kernel/core` | `main.c` (`kmain` init sequence), `boot_parameters.c` (kernel command line), `kernel_services.c`; `log/` (kernel log ring, [docs/kernel/logging.md](docs/kernel/logging.md), system console), `panic/` (`kernel_panic`, symbols, stack protector canary), `kexec/` |
| `kernel/mm`, `kernel/sched` | `physical/` (PMM, DMA), `virtual/` (VMM, guarded kernel stacks, user-memory helpers, [docs/kernel/kernel-hardening.md](docs/kernel/kernel-hardening.md)), `heap/`, `reclaim/` (reclaim, pressure, overcommit; `swap/` with zram); SMP EEVDF scheduler with per-CPU run queues, tickless timers, kernel lock ([docs/kernel/scheduler.md](docs/kernel/scheduler.md)) |
| `kernel/compatibility/linux` | Linux personality: the syscall table (`syscall.c`, `linux_uapi.h`) and one folder per area: `loader/` (ELF, exec), `process/` (tasks, wait; `credentials/`, `accounting/`, `proc/`), `signal/` (`signalfd/`), `memory/` (address spaces, mmap; `reclaim/` with OOM), `file/` (fd table; `pipe/`, `access/` locks and permissions, `inotify/`, `filesystem/`), `synchronization/` (`futex/`, `ntsync/`), `events/` (`event_files/` eventfd, timerfd, memfd; `poll/` poll, select, epoll), `io_uring/`, `cgroup/` (`controllers/`), `namespace/` (`ipc/`, `uts/`), `network/` (`unix/`, `inet/`, `packet/`, `netlink/`, `driver_socket/` for socket families the driver shim implements, interface ioctls), `terminal/` (tty; `pseudoterminal/`), `system/` (`time/`, `reboot/`, `log/` kmsg, statistics), `vdso/` ([docs/kernel/linux-abi.md](docs/kernel/linux-abi.md)) |
| `kernel/compatibility/windows` | NT syscalls, handles; `loader/` (PE64) |
| `kernel/compatibility/macos` | BSD/Mach traps; `loader/` (Mach-O) |
| `kernel/vfs` | VFS core at the top, `cache/` (dentries, node hash, page cache), `mount/` (disk auto-mount, `root_mount.c`), `block_device/` (`/dev` block nodes, block ioctls, SG_IO/HDIO/NVMe pass-through), `disk_filesystems/{ext4,fat,exfat,ntfs}/`, `pseudo_filesystems/{ramfs,devfs,procfs,sysfs}/`, `pstore/` (`backends/`): ramfs, devfs (`/dev/fb0`, `/dev/input/event*`, `/dev/shm`), procfs, sysfs (`/sys` device discovery), ext4 (read/write, journal), FAT16/32, exFAT, NTFS (read-only), refcounted vnodes and dentry cache, page cache with `msync` write-back, `/dev` block nodes, disk and partition auto-mount at `/mnt/<device>`, `root=PARTUUID=` root switch (`root_mount.c`), `mount(2)` ([docs/kernel/filesystems.md](docs/kernel/filesystems.md), [docs/desktop/installer.md](docs/desktop/installer.md)) |
| `kernel/power` | `system_power.c` (power-off, reboot), `device_cycle.c` (driver-model suspend/resume order), `sleep/`: s2idle and S3, freezer use, `/sys/power/{state,mem_sleep,pm_test}` ([docs/drivers/sleep.md](docs/drivers/sleep.md)) |
| `kernel/block` | block device registry, sector I/O and flush shared by every disk driver, MBR/GPT partitions, `queue/` (per-disk request queues: tags, completion by interrupt, timeouts, drain), `passthrough.h` (SMART and NVMe admin pass-through) ([docs/drivers/storage.md](docs/drivers/storage.md)) |
| `kernel/device` | driver model: buses, devices, drivers and classes, power-management ordering, uevents; `/sys` is built from it ([docs/drivers/driver-model.md](docs/drivers/driver-model.md)) |
| `kernel/lib` | small shared helpers: the one `memset`, bit and byte-order helpers, UBSAN; `checksum/` (CRC32, CRC32C), `compression/` (LZ4), `locks/` (sleeping, recursive and reader-writer locks), `crypto/` (random generator `random.c`; `primitives/` ChaCha20, BLAKE2s), `data_structures/` (AVL tree `balanced_tree.c`, range tree with largest-gap search, ID tables), `text/` (formatting, Unicode) |
| `kernel/drm` | Linux DRM ABI on `/dev/dri/card0` + `renderD128`: `mode_setting/` (KMS), `gem/`, `virtio/` (virtio-gpu ioctls) ([docs/drivers/graphics.md](docs/drivers/graphics.md)) |
| `kernel/driver_compatibility/linux` | Linux driver shim (LinuxKPI-style, built against upstream Linux 6.18 headers, grouped in `runtime/`, `memory/`, `device/`, `filesystem/`, `network/` (`socket/`, `algorithm/` AF_ALG), `system_call/` (user memory, call entry, poll forwarding), `graphics/`; only the `*_bridge*.c` files see kernel headers; one sleeping Linux lock serializes Linux code; runs virtio-rng, the cfg80211/mac80211 Wi-Fi stack, the Bluetooth stack ([docs/drivers/bluetooth.md](docs/drivers/bluetooth.md)) and, with `ocarina.drm=linux`, Linux's DRM core and `virtio_gpu`); upstream Linux code is fetched into ignored `third_party/linux/` ([docs](docs/drivers/linux-driver-compatibility.md)) |
| `kernel/net` | network stack: `core/` (interfaces incl. `lo`, packets, timers; `neighbour/` ARP/NDP cache), `dns/` (resolver), `ip/` (routing, raw, reassembly), `ipv4/` (`icmp/`, `dhcp/`), `ipv6/` (`addrconf/` SLAAC, `icmpv6/` with NDP, `dhcpv6/`), `filter/` (packet filter; `conntrack/`), `udp/`, `tcp/` (RFC 9293, SACK; `congestion/` CUBIC); the AF_INET socket families live in `kernel/compatibility/linux` ([docs/kernel/network-stack.md](docs/kernel/network-stack.md), drivers in [docs/drivers/network.md](docs/drivers/network.md)) |
| `distribution/desktop/` | `splash/` (boot splash, [docs/kernel/boot.md](docs/kernel/boot.md#boot-splash)); `wayland_compositor/`: the Wayland compositor (libwayland-server, pixman, libxkbcommon); `toolkit/`: the UI library `libocarina-toolkit.so.0` (window, input and focus, shapes, Inter text through FreeType + HarfBuzz, Fluent icons through nanosvg, buttons, fields, toggles, checkboxes, cards, dropdowns); `setup_wizard/`: `ocarina-setup` (page table and answer files: [docs/desktop/setup-wizard.md](docs/desktop/setup-wizard.md)). All built by `distribution/wayland.mk` into `build/wayland/` with the test client `distribution/userspace/wayland_test/`; the `compositor` and `setup` services start them; `make iso-wayland-test` adds the test client (`make test` step 29) ([docs/desktop/compositor.md](docs/desktop/compositor.md)) |
| `distribution/userspace/` | user programs: `drm_test/` (DRM smoke test), `alsa_test/` (ALSA smoke test), `uevent_test/` (USB hot-unplug uevent), `../installer/` (`ocarina-install`: GPT, FAT32, ext4 formatters, [docs/desktop/installer.md](docs/desktop/installer.md)), `install_test/` (step 26 service), `libc/syscall.h` |
| `tools/` | host tools (limine binaries, `make_splash_assets.py`), `test/smoke_test.sh` with the tests it runs grouped in `test/{common,services,acpi,linux_abi,graphics,hardware,storage,memory,system,bluetooth,wine}/`, `gpu/` (QEMU GPU profiles, VFIO binding; `make test-gpu`, [docs/drivers/gpu-testing.md](docs/drivers/gpu-testing.md)) |

GUI architecture: the kernel only exposes devices (`/dev/fb0`, evdev, shm, AF_UNIX). All drawing happens in userspace
(the Wayland compositor + client apps over `$XDG_RUNTIME_DIR/wayland-0`). Never add new GUI code to the kernel.

## Known pitfalls
- User memory only through `kernel/mm/virtual/user_memory.h` (`copy_from_user`, `put_user`, …): SMAP faults on any other access ([docs/kernel/kernel-hardening.md](docs/kernel/kernel-hardening.md)).
- Kernel stacks live outside the HHDM (guard pages, `kernel/mm/virtual/kernel_stack.c`): never `virt_to_phys` a stack buffer or DMA from it.
- The kernel builds with `-fstack-protector-strong -mstack-protector-guard=global` and `-ftrivial-auto-var-init=zero`; code that runs before `stack_protector_initialize()` must not return through a protected frame.
- Limine base revision 3: no lower-half identity map, the HHDM covers only RAM-like memory; map ACPI and firmware tables with `vmm_map_firmware_memory`.
- PTE address mask must be `& 0x000FFFFFFFFFF000ULL` (NX bit is not part of the address).
- Set EFER.NXE before any NX mapping. First ring-3 entry uses IRETQ, not SYSRETQ.
- GS base: `MSR_GS_BASE=&per_cpu_data`, `MSR_KERNEL_GS_BASE=0`, `swapgs` on entry/exit.
- Kernel CFLAGS disable SSE/MMX/red zone and use `-mcmodel=kernel`. Any Rust or other code linked in must match.
