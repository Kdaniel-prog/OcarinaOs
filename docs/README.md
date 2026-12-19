# OcarinaOs documentation

Detailed explanations live here. Code comments stay short, one line at most.
Review and update this folder after every task.

| Doc | Contents |
|-----|----------|
| [architecture.md](architecture.md) | Layers, layer rules, Game Layer (Wine/Proton), networking, package manager |
| [desktop/ui-design.md](desktop/ui-design.md) | Windows 11-style design system: tokens, fonts, icons, shell components |
| [desktop/compositor.md](desktop/compositor.md) | U1: the userspace Wayland compositor (running), then the UI toolkit, setup wizard and shell |
| [desktop/setup-wizard.md](desktop/setup-wizard.md) | The setup wizard: page table, page hooks, navigation, answer files, how to add a page |
| [design/](design) | UI mockups (PNG), their HTML/CSS/JS source, Fluent UI System Icons (MIT) and one CC0 icon, listed in `icons/SOURCES.md`, the official logo source |
| [claude-hardware-tasks.md](claude-hardware-tasks.md) | 40 hardware tasks, ownership and acceptance tests |
| [drivers/sleep.md](drivers/sleep.md) | Linux task freezer, test instructions and remaining sleep requirements |
| [drivers/i2c.md](drivers/i2c.md) | Laptop I2C controller and HID descriptor tests |
| [hardware.md](hardware.md) | Hardware support matrix, driver priorities, GPU (AMD/NVIDIA/Intel) plan |
| [drivers/storage.md](drivers/storage.md) | Block layer, ATA PIO, AHCI, NVMe, virtio-blk: design, interrupts, hot-unplug, limits |
| [drivers/audio.md](drivers/audio.md) | ALSA `/dev/snd` (PCM, control, timer), Intel HDA, virtio-snd, remaining gaps |
| [drivers/usb.md](drivers/usb.md) | xHCI, USB core, HID, hubs, mass storage on the block layer, interrupts |
| [drivers/bluetooth.md](drivers/bluetooth.md) | Bluetooth: Linux `net/bluetooth` through the shim, `AF_BLUETOOTH`, pairing consent, HID input, the BlueZ test |
| [drivers/input.md](drivers/input.md) | evdev nodes per device, HID report descriptor parser and its Linux-style mapping |
| [drivers/network.md](drivers/network.md) | Network interface layer, Ethernet drivers (e1000, e1000e, virtio-net, RTL8139, r8169, igc), what is untested |
| [drivers/graphics.md](drivers/graphics.md) | VirtIO-GPU 2D/virgl 3D, `/dev/dri` DRM ABI coverage, Mesa plan, limits |
| [drivers/gpu-testing.md](drivers/gpu-testing.md) | GPU test suite: QEMU profiles, synthetic devices, VFIO passthrough (RX 9070 steps), bare-metal test, AMD/NVIDIA/Intel compatibility matrix |
| [drivers/linux-driver-compatibility.md](drivers/linux-driver-compatibility.md) | Linux driver compatibility layer (H7): shim architecture, API mapping, virtio-rng proof, DRM/Wi-Fi stage tickets, licensing |
| [security/permissions.md](security/permissions.md) | App permissions: app identity, Allow/Ask/Never per app, kernel and compositor enforcement, prompts, games and launchers |
| [kernel/memory.md](kernel/memory.md) | Physical allocator, kernel heap, accounting tags, `/proc/meminfo`, heap debugging, leak test |
| [kernel/kernel-hardening.md](kernel/kernel-hardening.md) | Kernel hardening: user-memory copy helpers and exception table, register-state checks, SMEP/SMAP/UMIP, their tests |
| [kernel/init.md](kernel/init.md) | `/sbin/init` (PID 1): service files, restart policy, boot splash progress, shutdown; reparenting, subreapers, PID 1 protection, `reboot(2)` |
| [kernel/process-management.md](kernel/process-management.md) | Accounting, `/proc/<pid>`, job control, pseudoterminals and sessions, namespaces (UTS, IPC, `setns`, nsfs), resource limits |
| [kernel/linux-abi.md](kernel/linux-abi.md) | Linux personality: syscall coverage, threads, signals, memory, blocking primitive, known gaps |
| [kernel/filesystems.md](kernel/filesystems.md) | VFS (vnodes, dentry cache, open files), ramfs/devfs/procfs, ext4 (read-write, journal), FAT16/32 and exFAT (read-write), NTFS (read-only), partitions and disk mounting, durability, test autostart |
| [desktop/installer.md](desktop/installer.md) | `ocarina-install` (GPT, FAT32 ESP with Limine, ext4 root), `mount(2)`, `root=PARTUUID=` boot from disk, dirty/clean state, test, what is left |
| [kernel/crash-capture.md](kernel/crash-capture.md) | Kernel panic path, pstore (`efi_pstore`, `ramoops`, `/sys/fs/pstore`), `/proc/sysrq-trigger`, `kexec_load` and `reboot(2)`, what is left |
| [testing.md](testing.md) | `make test` smoke tests: what they check, rules; `make analyze` static analysis, the UBSAN kernel, fuzzing |
| [kernel/boot.md](kernel/boot.md) | Limine boot entries (normal, safe mode, recovery), the userspace boot splash, kernel command line parameters, testing one entry |
| [kernel/logging.md](kernel/logging.md) | Kernel log ring, serial and screen consoles, `/dev/kmsg` and `syslog(2)`, the system console, kernel panics and fatal faults |
| [drivers/platform.md](drivers/platform.md) | ACPI, LAPIC/IOAPIC, interrupt vectors, MSI/MSI-X/INTx API for drivers, kernel services thread, ECAM, SMP bring-up, spinlocks, wait queues, idle |
| [kernel/scheduler.md](kernel/scheduler.md) | EEVDF scheduler on all CPUs, kernel lock, TLB shootdown, tickless timers and clock, lock order, CPU offline design |
| [roadmap.md](roadmap.md) | Goal, strategy for running Windows/Linux games, phase plan |
| [backlog.md](backlog.md) | What is still missing, as agent-sized tickets in waves (leaks, performance, hardware), quality bar, AI datacenter edition idea |
| [research/language-choice.md](research/language-choice.md) | C vs Rust vs Zig vs C++ for the kernel and userspace |
| [research/hardware-audit-2026-12-16.md](research/hardware-audit-2026-12-16.md) | Hardware and architecture audit: hardware checklist, sleep gaps, folder layout and the proposed HW-01..HW-12 order |
| [review/2026-12-13-code-review.md](review/2026-12-13-code-review.md) | Code review of the kernel at `9b3b39e`: bugs ranked by severity, algorithms, clean code, architecture, proposed REV tickets |
