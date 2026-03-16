![ocarina](https://github.com/user-attachments/assets/e56dd612-76ad-4068-bf7c-84d51a03f6c2)# OcarinaOs

A hybrid kernel OS that natively runs **Linux (ELF)**, **Windows (PE)**, and **macOS (Mach-O)** binaries from a single kernel — no emulation, no virtual machines — with a modern graphical desktop environment.

## Architecture

```
User Space
  ├── Linux Programs  (ELF)    →  libc / glibc
  ├── Windows Programs (PE)    →  ntdll / kernel32 stubs
  └── macOS Programs (Mach-O)  →  libSystem stubs

Subsystem Interface Layer
  ├── Linux Personality   – ELF loader, ~35 syscalls, SYSCALL/SYSRET, /proc, /dev
  ├── Windows Personality – PE64 loader, NT syscall routing, NtWriteFile/NtCreateFile/…
  └── macOS Personality   – Mach-O loader, BSD table (512) + Mach trap table (32)

Common Kernel Core
  ├── Unified Scheduler   (round-robin, PERSONALITY_KERNEL/LINUX/WINDOWS/MACOS)
  ├── Memory Manager      (PMM bitmap + VMM 4-level paging + 2 MB kernel heap)
  ├── VFS Layer           (vnode abstraction, ramfs root, devfs, procfs)
  └── IPC Bridge          (POSIX fd ↔ NT HANDLE, shared vnode file objects)

HAL – Hardware Abstraction Layer
  ├── cpu/      – x86_64 GDT/TSS, IDT, PIC, IRQ stubs, SYSCALL entry
  ├── display/  – 32 bpp framebuffer, 2D primitives, BGA 1280×720, VirtIO-GPU, PSF2 font, font atlas
  ├── input/    – PS/2 keyboard (US/HU/DE/FR layouts, AltGr), PS/2 mouse
  ├── platform/ – serial COM1, PIT 100 Hz, Limine requests, EFI firmware entry
  ├── net/      – Wi-Fi, Bluetooth, LAN stubs
  ├── audio/    – Sound device stub
  └── storage/  – ATA PIO read/write driver

Desktop Environment
  ├── Boot splash     – graphical panel, animated progress bar, F2/DEL → BIOS (loading screen only)
  ├── OOBE Wizard     – 8-page first-run setup: language, account, keyboard, date/time, sound, disk
  ├── i18n System     – 15 OS display languages (EN/HU/DE/FR/ES/IT/PT/PL/NL/SV/CS/RO/TR/FI/NO)
  ├── Settings save   – wizard config persisted to chosen partition (ATA write); restored on next boot
  ├── Desktop         – dark background, dot grid, bottom taskbar with app buttons
  ├── System Tray     – Wi-Fi, Bluetooth, LAN, volume, mic, keyboard layout manager, clock
  ├── Kbd layout mgr  – add / remove / set-default layouts from tray popup (up to 4 active)
  ├── Window Manager  – 16 windows, z-stack, minimize/maximize/drag/close
  ├── GUI widgets     – canvas, compositor, button, label, textbox (kernel/gui/)
  └── Built-in apps   – Terminal, File Manager, Text Editor, System Info
```

---

## Phase Status

| # | Phase | Description | Status |
|---|-------|-------------|--------|
| 1 | **Bootloader + PMM** | Limine UEFI/BIOS boot, COM1 serial, bitmap PMM | ✅ Done |
| 2 | **VMM + IDT + Scheduler** | 4-level paging, GDT/TSS, PIT 100 Hz, round-robin scheduler | ✅ Done |
| 3 | **Linux Personality** | ELF64 loader, ~35 Linux syscalls, SYSCALL/SYSRET, IRETQ ring-3 | ✅ Done |
| 4 | **Windows Personality** | PE64 loader, NT syscall routing, NtWriteFile/NtTerminateProcess/NtClose | ✅ Done |
| 5 | **VFS + IPC Bridge** | vnode abstraction, ramfs/devfs/procfs, NtCreateFile/NtReadFile, sys_open→VFS | ✅ Done |
| 6 | **macOS Personality** | Mach-O loader, BSD table (512) + Mach trap table (32) | ✅ Done |
| 7 | **Framebuffer + kshell** | 32 bpp console, 8×8 font, color/scroll, interactive ring-0 shell | ✅ Done |
| 8 | **PS/2 mouse + 2D gfx** | IRQ12 driver, software arrow cursor, gfx primitives (rect/line/ellipse) | ✅ Done |
| 9 | **Heap + Window Manager** | 2 MB first-fit heap, WM with 16 windows, title bar, `on_draw` callback | ✅ Done |
| 10 | **Window dragging** | Mouse move handler, drag by title bar, boundary clamping | ✅ Done |
| 11 | **Desktop environment** | Boot splash (F2→BIOS loading-screen only), dark desktop, taskbar, terminal window | ✅ Done |
| 12 | **App launcher / taskbar** | 4 built-in apps, clickable taskbar, `on_draw` app callbacks | ✅ Done |
| 13 | **Keyboard layout system** | US/HU/DE/FR layouts, AltGr, runtime `setlang`, global F2 IRQ callback | ✅ Done |
| 14 | **Compositor / Z-ordering** | z_stack[], minimize/maximize/restore, z_sync_fields(), wm_raise/lower | ✅ Done |
| 15 | **OOBE Setup Wizard** | 8-page first-run wizard: language, username, kbd layout, date/time, sound, disk setup | ✅ Done |
| 16 | **i18n + Settings persistence** | 15 OS display languages; ATA write; config saved to partition; wizard skipped on next boot | ✅ Done |
| 17 | **Taskbar keyboard manager** | Tray popup: add/remove/set-default layouts (up to 4); state persisted across reboots | ✅ Done |
| 18 | **Interactive windows** | Keyboard routing to focused window, interactive Terminal app, taskbar clock | ⏳ Next |
| 19 | **File Explorer + Context menu** | Directory navigation, search bar, right-click context menu | 🔲 Planned |
| 20 | **Settings app + Wallpaper** | Settings window (display/user/layout), solid/gradient wallpaper selector | 🔲 Planned |
| 21 | **Working Text Editor** | Keyboard input in editor window, cursor, line editing, save to ramfs | 🔲 Planned |
| 22 | **RTC + Window resize** | x86 CMOS RTC driver, drag-to-resize windows, scrollbar widget | 🔲 Planned |
| 23 | **App Launcher + Notifications** | Spotlight-style run dialog, toast notification overlay | 🔲 Planned |
| 24 | **Network stack** | virtio-net or e1000, TCP/IP, HTTP | 🔲 Planned |
| 25 | **Full POSIX / glibc** | Dynamic linking, more syscalls, shared libraries | 🔲 Planned |

---

## What Is Working (confirmed in QEMU)

### Boot & HAL
- **Limine bootloader** — UEFI + BIOS dual boot, loads kernel ELF + userspace modules
- **Serial (COM1)** — all kernel messages; mirrored to terminal window in desktop mode
- **PMM** — bitmap allocator over Limine memory map + `pmm_alloc_contiguous(n)` for DMA
- **VMM** — 4-level x86_64 paging, kernel higher-half, HHDM, per-process pagemaps
- **GDT** — ring-0 + ring-3 segments, 64-bit TSS, `swapgs` kernel stack switch
- **IDT** — 256 entries, PIC remapped (IRQ0→32, IRQ1→33, IRQ12→44), raw NASM iretq handlers
- **PIT** — 100 Hz timer via IRQ0
- **PS/2 keyboard** — IRQ1, scancode set 1, ring buffer, AltGr tracking, F1–F12 codes
- **Keyboard layouts** — US QWERTY, HU 101, DE QWERTZ, FR AZERTY; runtime switching
- **F2/DEL → BIOS** — triggers only during the boot loading screen (disabled in wizard + desktop)
- **PS/2 mouse** — IRQ12, 3-byte packets, Y-inversion, absolute position
- **ATA PIO driver** — read + write, used for config persistence
- **BGA driver** — 1280×720×32bpp via Bochs VBE I/O (QEMU `-vga std`)
- **VirtIO-GPU driver** — RESOURCE_CREATE_2D, ATTACH_BACKING, TRANSFER, FLUSH (UEFI mode)
- **EFI firmware entry** — `OsIndications` variable → warm reset to BIOS UI
- **ACPI shutdown** — port 0x604 fallback

### Kernel Core
- **Heap** — 2 MB BSS array, first-fit free-list, `kmalloc`/`kfree` with coalescing
- **Scheduler** — round-robin, per-process pagemap switch, personality-aware
- **VFS** — vnode/ops abstraction, mount table, path resolution
- **ramfs** — in-memory root `/`, hosts `/dev` and `/proc`
- **devfs** — `/dev/null`, `/dev/zero`, `/dev/serial`
- **procfs** — `/proc/version`, `/proc/self/status`
- **IPC bridge** — `ipc_fd_to_handle` / `ipc_handle_to_fd`, vnode-backed file objects
- **i18n locale** — `loc(str_id)` returns current-language string; 15 languages, fallback to EN

### Personalities
- **Linux** — ELF64 loader, ~35 syscalls, `hello` binary runs
- **Windows** — PE64 loader, NT syscalls, `wintest.exe` runs
- **macOS** — Mach-O loader, BSD+Mach syscalls, `mactest` runs

### Graphics & Desktop
- **gfx layer** — rect, line, ellipse, rounded-rect, gradient, pixel primitives; all clipped
- **PSF2 font** — Terminus 8×16 rendered via `hal/display/psf.c` at scales 1/2/3
- **Font atlas** — pre-baked glyph atlas (`hal/display/font_atlas.c`) for UI text
- **Software cursor** — 12×19 px arrow, saves/restores background
- **Window Manager** — 16 windows, z_stack[], z_sync_fields(), minimize/maximize/drag/close
- **Boot splash** — animated progress bar, F2/DEL → BIOS during loading screen only
- **OOBE Wizard** — 8-page setup: Welcome → Language → Account → Keyboard → Date/Time → Sound → Disk Setup → Done
- **Language page** — 15 OS display languages in a 3-column grid; updates all subsequent pages instantly
- **Disk Setup page** — lists ATA drives + partitions; user picks install target
- **Settings save** — `ocarina_cfg_t` (512-byte packed struct) written to `part_lba+1` via ATA write
- **Boot restore** — scans MBR partition tables on boot; if valid config found, restores settings and skips wizard
- **Desktop** — dark bg, dot grid, watermark, 48 px taskbar, app buttons
- **System tray** — Wi-Fi, Bluetooth, LAN, volume, mic, notification bell, keyboard layout badge, clock
- **Keyboard tray popup** — shows active layouts; star = set default, × = remove, "+ Add Language" → sub-panel
- **kshell** — state-machine shell, routed via `fb_char_hook` to terminal widget
- **GUI widgets** — canvas, compositor, button (hover/press), label, textbox (placeholder, cursor)

### Built-in Applications (static display — keyboard input coming in next phase)
- **Terminal info** — uptime, heap, thread list with personality labels
- **File Manager** — lists `/` ramfs, directory/file indicators, selection highlight
- **Text Editor** — loads ramfs files, line-numbered read-only view
- **System Info** — neofetch-style: OS, kernel, personalities, uptime, heap, PCI

---

## Directory Structure

```
OcarinaOs/
├── boot/                          – Limine config
├── hal/
│   ├── cpu/                       – GDT, IDT, per_cpu, irq.asm, syscall.asm
│   ├── display/                   – fb, gfx, bga, virtio_gpu, psf, font_atlas, font_data
│   ├── input/                     – kbd, kbd_layout, mouse
│   ├── audio/                     – sound
│   ├── net/                       – wifi, bluetooth, lan
│   ├── storage/                   – ata (PIO read/write)
│   └── platform/                  – serial, pit, firmware, limine_requests, limine.h
├── include/
│   ├── assets/
│   │   ├── fonts/                 – font14.h, font22.h (baked glyph data)
│   │   ├── icons/                 – tray_icons.h (20×20 icon masks)
│   │   └── images/                – logo_data.h, title_text.h, loading_text.h
│   └── ocarina_cfg.h              – On-disk config struct (512 bytes, magic + checksum)
├── kernel/
│   ├── core/main.c                – kmain: full init sequence
│   ├── mm/                        – PMM, VMM, heap
│   ├── sched/                     – Scheduler, process/thread, context_switch.asm
│   ├── linux/                     – Linux personality (ELF loader + syscalls)
│   ├── windows/                   – Windows personality (PE64 loader + NT syscalls)
│   ├── macos/                     – macOS personality (Mach-O loader + BSD/Mach)
│   ├── vfs/                       – VFS core + ramfs + devfs + procfs
│   ├── ipc/                       – fd ↔ HANDLE IPC bridge
│   ├── security/                  – capability + permission stubs
│   ├── clipboard/                 – kernel clipboard
│   ├── i18n/                      – locale system: 15 languages, loc(str_id) API
│   ├── wm/wm.c/h                  – Window manager (z-stack, drag, min/max)
│   ├── gui/                       – surface, compositor, canvas, widget, button, label, textbox, taskbar
│   ├── shell/kshell.c/h           – Interactive ring-0 kernel shell
│   ├── boot/boot_flow.c/h         – Splash → wizard (or config restore) → desktop
│   ├── setup/setup_wizard.c/h     – 8-page OOBE wizard + ATA config save
│   └── desktop/
│       ├── desktop.c/h            – Desktop bg + taskbar event loop
│       ├── terminal.c/h           – Terminal widget (70×32, scroll)
│       ├── apps.c/h               – Built-in apps: Terminal, FM, Editor, SysInfo
│       └── partmgr.c/h            – Partition manager (Disk Setup wizard page)
├── userspace/                     – Test binaries (ELF / PE64 / Mach-O flat-bin)
├── tools/limine/                  – Limine bootloader binaries
├── kernel/linker.ld               – Higher-half linker script (-2 GB)
└── Makefile
```

---

## Build & Run

**Requirements (WSL2 / Ubuntu):**
```bash
sudo apt install nasm gcc-x86_64-linux-gnu binutils xorriso
```

**Build:**
```bash
cd /mnt/b/codes/OcarinaOs
make clean && make && make iso
```

**Run — BIOS mode (BGA 1280×720):**
```bash
make run
```

**Run — UEFI mode with VirtIO-GPU:**
```bash
sudo apt install ovmf
make run-uefi
```

**Run from PowerShell:**
```powershell
& "C:\Program Files\qemu\qemu-system-x86_64.exe" `
    -cdrom "b:\codes\OcarinaOs\ocarina.iso" `
    -m 256M -vga std -serial stdio -no-reboot -no-shutdown
```

---

## Boot Flow

```
Power on
  └── Limine BIOS/UEFI
        └── kmain()
              ├── HAL init: fb, gfx, kbd, mouse, serial, idt, gdt, pit, ata
              ├── Heap, VMM, scheduler, VFS, WM, taskbar init
              ├── Linux + Windows + macOS personality threads queued
              └── boot_flow_run()
                    ├── Draw splash + PCI scan + animated progress bar
                    ├── 5-second BIOS countdown modal (F2/DEL active HERE only)
                    ├── kbd_f2_callback = NULL  ← F2/DEL disabled from this point
                    ├── Scan ATA drives for saved ocarina_cfg_t
                    │     ├── Found  → restore settings, skip wizard → desktop_start()
                    │     └── Not found → setup_wizard_run()
                    │                       └── 8 pages (Language→Account→Kbd→
                    │                           DateTime→Sound→DiskSetup→Done)
                    │                           On Done: ATA write config to partition
                    └── desktop_start()
                          ├── Desktop bg + taskbar + system tray
                          ├── wm_open("Terminal") + kshell_init()
                          └── Event loop: mouse → WM → taskbar → kbd → kshell
```

---

## OS Languages (i18n)

The OS display language is independent of the keyboard hardware layout.
Terminal commands and shell output are always in English.

| Code | Language | Code | Language |
|------|----------|------|----------|
| `en` | English  | `nl` | Dutch    |
| `hu` | Hungarian | `sv` | Swedish  |
| `de` | German   | `cs` | Czech    |
| `fr` | French   | `ro` | Romanian |
| `es` | Spanish  | `tr` | Turkish  |
| `it` | Italian  | `fi` | Finnish  |
| `pt` | Portuguese | `no` | Norwegian |
| `pl` | Polish   |      |          |

---

## Keyboard Layouts

| ID | Name | Notes |
|----|------|-------|
| `us` | US QWERTY | Default |
| `hu` | HU 101 | QWERTZ, ő ű á é í ó ö ü, AltGr symbols |
| `de` | DE QWERTZ | QWERTZ, ä ö ü ß, AltGr: @ € { } |
| `fr` | FR AZERTY | AZERTY, accented row, AltGr symbols |

Up to 4 layouts can be active simultaneously. Switch via the taskbar tray icon or `setlang <id>` in the shell. F2/DEL only enters firmware setup during the loading screen.

---

## Shell Commands

| Command | Description |
|---------|-------------|
| `help` | List all commands |
| `clear` | Clear terminal |
| `version` | OS version + keyboard layout |
| `ps` | Thread list (TID/PID/personality/state) |
| `uptime` | Seconds since boot |
| `mem` | Heap usage |
| `ls [path]` | List directory |
| `cat <path>` | Print file |
| `mkdir/touch/rm/write` | ramfs file operations |
| `neofetch` | System info panel |
| `setlang <id>` | Switch layout: `us` `hu` `de` `fr` |
| `win open/list/close` | Window management |
| `bios` | Reboot to firmware setup |
| `shutdown` | Power off |
| `reboot` | Warm reboot |

---

## Tech Stack

| Component | Language / Tool |
|-----------|----------------|
| HAL assembly | NASM (elf64) |
| Kernel core | C11 — `x86_64-linux-gnu-gcc` |
| Personality layers | C |
| Userspace test binaries | NASM flat-bin |
| Build system | GNU Make |
| Bootloader | Limine v8 (UEFI + BIOS) |
| Emulator | QEMU x86_64 |

---

## Final Vision

OcarinaOs aims to be a full modern OS:

- **Runs Linux, Windows, and macOS apps natively** — no VM, no emulation overhead
- **Full POSIX + Win32 + Darwin ABI** — apps just work without recompilation
- **Modern GUI desktop** — compositor, app launcher, file manager, settings, wallpaper
- **Gaming** — anti-cheat compatible via signed driver model + Secure Boot attestation
- **Server mode** — headless, SSH, containers, POSIX shell
- **Security** — signed kernel modules, capability-based permissions, sandboxed apps

---

## References

- [Limine Boot Protocol](https://github.com/limine-bootloader/limine)
- [OSDev Wiki](https://wiki.osdev.org)
- [Linux kernel](https://github.com/torvalds/linux) — syscall ABI reference
- [ReactOS](https://github.com/reactos/reactos) — NT implementation reference
- [WSL1 architecture](https://learn.microsoft.com/en-us/archive/blogs/wsl/) — dual-personality precedent
- Mach microkernel design papers
