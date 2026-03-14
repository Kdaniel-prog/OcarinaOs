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
  ├── x86_64, UEFI/Limine, GDT, IDT, PIC, PIT (100 Hz), PS/2 kbd + mouse
  ├── 32 bpp linear framebuffer, 8×8 bitmap font, scroll, colour
  ├── Keyboard layout system (US/HU/DE/FR, AltGr, runtime switching)
  └── EFI Runtime Services (firmware setup entry, ACPI shutdown)

Desktop Environment
  ├── Boot splash      – graphical panel, dot grid, animated progress bar, F2 → BIOS
  ├── OOBE Wizard      – first-run setup: username, keyboard layout, date/time (5 pages)
  ├── Desktop          – dark background, dot grid, bottom taskbar with app buttons
  ├── Window Manager   – 16 windows, z-stack w/ sync, minimize/maximize/drag/close
  ├── GUI widgets      – canvas, compositor, button, label, textbox (kernel/gui/)
  └── Built-in apps    – Terminal (info), File Manager, Text Editor, System Info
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
| 11 | **Desktop environment** | Boot splash (F2→BIOS), dark desktop, taskbar, terminal window | ✅ Done |
| 12 | **App launcher / taskbar** | 4 built-in apps, clickable taskbar, `on_draw` app callbacks | ✅ Done |
| 13 | **Keyboard layout system** | US/HU/DE/FR layouts, AltGr, runtime `setlang`, global F2 IRQ callback | ✅ Done |
| 14 | **Compositor / Z-ordering** | z_stack[], minimize/maximize/restore, z_sync_fields(), wm_raise/lower | ✅ Done |
| 15 | **OOBE Setup Wizard** | 5-page first-run wizard: username, kbd layout, date/time; modern panel UI | ✅ Done |
| 16 | **Interactive windows** | Keyboard routing to focused window, interactive Terminal app, taskbar clock | ⏳ Next |
| 17 | **File Explorer + Context menu** | Directory navigation, search bar, right-click context menu | 🔲 Planned |
| 18 | **Settings + Wallpaper** | Settings app (display/user/layout), solid/gradient wallpaper selector | 🔲 Planned |
| 19 | **Working Text Editor** | Keyboard input in editor window, cursor, line editing, save to ramfs | 🔲 Planned |
| 20 | **RTC + Window resize** | x86 CMOS RTC driver, drag-to-resize windows, scrollbar widget | 🔲 Planned |
| 21 | **App Launcher + Notifications** | Spotlight-style run dialog, toast notification overlay | 🔲 Planned |
| 22 | **Storage driver** | ATA/AHCI PIO driver, FAT32 read, persistent files survive reboot | 🔲 Planned |
| 23 | **Network stack** | virtio-net or e1000, TCP/IP, HTTP | 🔲 Planned |
| 24 | **Full POSIX / glibc** | Dynamic linking, more syscalls, shared libraries | 🔲 Planned |

---

## Desktop Roadmap — What Is Missing

The kernel and personality layers are complete. The current focus is the **desktop experience**.

### Critical (blocks interactivity)
| Feature | Blocker | Files to touch |
|---------|---------|----------------|
| Keyboard → focused window routing | All kbd goes to kshell; app windows receive nothing | `desktop.c`, `wm.h/c` |
| Interactive Terminal window | Needs kbd routing + per-window kshell state | `apps.c`, new `terminal_app.c` |
| Taskbar clock | `tick_count` available, just needs draw call | `desktop.c` |

### High Priority (modern desktop feel)
| Feature | Notes |
|---------|-------|
| File Explorer navigation | Enter directories, Up button, path breadcrumb |
| File search | Recursive ramfs search by name |
| Right-click context menu | Overlay panel, dismiss on click outside |
| Wallpaper system | Solid colour picker or gradient engine |
| Settings app | User info, keyboard layout, display brightness |

### Infrastructure
| Feature | Notes |
|---------|-------|
| RTC driver | CMOS I/O ports 0x70/0x71, read hour/min/sec/date |
| Window resize | Drag bottom-right corner, clamp minimum size |
| Scrollbar widget | Needed for File Explorer and Text Editor |
| Working Text Editor | Keyboard input in window, line buffer, save |
| Notification toasts | Small overlay in bottom-right, auto-dismiss |

---

## What Is Working (confirmed in QEMU)

### Boot & HAL
- **Limine bootloader** — UEFI + BIOS dual boot, loads kernel ELF + userspace modules
- **Serial (COM1)** — all kernel messages; mirrored to terminal window in desktop mode
- **PMM** — bitmap allocator over Limine memory map
- **VMM** — 4-level x86_64 paging, kernel higher-half, HHDM, per-process pagemaps
- **GDT** — ring-0 + ring-3 segments, 64-bit TSS, `swapgs` kernel stack switch
- **IDT** — 256 entries, PIC remapped (IRQ0→32, IRQ1→33, IRQ12→44), raw NASM iretq handlers
- **PIT** — 100 Hz timer via IRQ0
- **PS/2 keyboard** — IRQ1, scancode set 1, ring buffer, AltGr tracking, F1–F12 codes
- **Keyboard layouts** — US QWERTY, HU 101, DE QWERTZ, FR AZERTY; runtime switching
- **F2 → BIOS** — global IRQ callback; works from splash, wizard, desktop, shell
- **PS/2 mouse** — IRQ12, 3-byte packets, Y-inversion, absolute position
- **Framebuffer** — Limine 32 bpp, 8×8 bitmap font, color, scroll, silent/hook mode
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

### Personalities
- **Linux** — ELF64 loader, ~35 syscalls, `hello` binary runs
- **Windows** — PE64 loader, NT syscalls, `wintest.exe` runs
- **macOS** — Mach-O loader, BSD+Mach syscalls, `mactest` runs

### Graphics & Desktop
- **gfx layer** — rect, line, ellipse, pixel primitives; all clipped
- **Software cursor** — 12×19 px arrow, saves/restores background
- **Window Manager** — 16 windows, z_stack[], z_sync_fields(), minimize/maximize/drag/close
- **Boot splash** — animated progress bar, PCI scan, F2 → BIOS at any time
- **OOBE Wizard** — 5-page setup (welcome → username → kbd layout → date/time → done)
- **Desktop** — dark bg, dot grid, watermark, 28 px taskbar, 5 app buttons
- **Terminal window** — 70×32 char grid, per-char colour, scroll, `on_draw` repaint
- **kshell** — state-machine shell, routed via `fb_char_hook` to terminal widget
- **GUI widgets** — canvas, compositor, button (hover/press), label, textbox (placeholder, cursor)

### Built-in Applications (static display only — no keyboard input yet)
- **Terminal info** — uptime, heap, thread list with personality labels
- **File Manager** — lists `/` ramfs, directory/file indicators, selection highlight
- **Text Editor** — loads ramfs files, line-numbered read-only view
- **System Info** — neofetch-style: OS, kernel, personalities, uptime, heap, PCI

---

## Directory Structure

```
OcarinaOs/
├── boot/                        – Limine config
├── hal/                         – Hardware Abstraction Layer
│   ├── serial.c/h               – COM1 debug
│   ├── fb.c/h                   – 32bpp framebuffer + silent/hook APIs
│   ├── gfx.c/h                  – 2D primitives + software cursor
│   ├── kbd.c/h                  – PS/2 keyboard, AltGr, F2 callback
│   ├── kbd_layout.c/h           – Layout tables (US/HU/DE/FR)
│   ├── mouse.c/h                – PS/2 mouse, callbacks
│   ├── firmware.c/h             – EFI setup entry + ACPI shutdown
│   ├── idt.c/h                  – IDT + PIC remap
│   ├── irq.asm                  – Raw NASM IRQ handlers
│   ├── pit.c/h                  – PIT 100 Hz
│   ├── gdt.c/h                  – GDT ring-3 + TSS
│   ├── syscall.asm              – SYSCALL stub + IRETQ ring-3 entry
│   └── limine_requests.c/h      – Limine protocol (memmap/HHDM/fb/EFI)
├── kernel/
│   ├── core/main.c              – kmain: init sequence
│   ├── mm/                      – PMM, VMM, heap
│   ├── sched/                   – Scheduler, process/thread, context switch
│   ├── linux/                   – Linux personality (ELF + syscalls)
│   ├── windows/                 – Windows personality (PE64 + NT syscalls)
│   ├── macos/                   – macOS personality (Mach-O + BSD/Mach)
│   ├── vfs/                     – VFS core + ramfs + devfs + procfs
│   ├── ipc/                     – fd ↔ HANDLE IPC bridge
│   ├── wm/wm.c/h                – Window manager (z-stack, minimize/maximize/drag)
│   ├── gui/                     – Widget toolkit: canvas, compositor, button, label, textbox
│   ├── shell/kshell.c/h         – Interactive ring-0 kernel shell
│   ├── boot/boot_flow.c/h       – Splash + PCI scan + wizard launch + desktop launch
│   ├── setup/setup_wizard.c/h   – First-run OOBE wizard (5 pages, mouse+kbd)
│   └── desktop/
│       ├── desktop.c/h          – Desktop bg + taskbar + event loop
│       ├── terminal.c/h         – Terminal widget (70×32, scroll, on_draw)
│       └── apps.c/h             – Built-in apps: Terminal, FM, Editor, SysInfo
├── userspace/                   – Test binaries (ELF / PE64 / Mach-O)
├── tools/limine/                – Limine bootloader binaries
├── kernel/linker.ld             – Higher-half linker script (-2 GB)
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

**Run in QEMU (PowerShell):**
```powershell
& "C:\Program Files\qemu\qemu-system-x86_64.exe" `
    -cdrom "b:\codes\OcarinaOs\ocarina.iso" `
    -m 256M -serial stdio -no-reboot -no-shutdown
```

---

## Boot Flow

```
Power on
  └── Limine BIOS/UEFI
        └── kmain()
              ├── fb silent, kbd/mouse/heap/wm/sched/VFS init
              ├── kbd_f2_callback = firmware_enter_setup  (F2 active globally)
              ├── Linux + Windows + macOS threads queued
              └── boot_flow thread
                    ├── Draw splash + PCI scan + progress bar
                    ├── setup_wizard_run()    ← first-run OOBE (5 pages)
                    └── desktop_start()
                          ├── Desktop bg + taskbar
                          ├── wm_open("Terminal") + kshell_init()
                          └── Event loop: mouse → WM → taskbar → kbd → kshell
```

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

## Keyboard Layouts

| ID | Name | Notes |
|----|------|-------|
| `us` | US QWERTY | Default |
| `hu` | HU 101 | QWERTZ, ő ű á é í ó ö ü, AltGr symbols |
| `de` | DE QWERTZ | QWERTZ, ä ö ü ß, AltGr: @ € { } |
| `fr` | FR AZERTY | AZERTY, accented row, AltGr symbols |

Switch with `setlang hu`. F2 always enters firmware setup.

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
