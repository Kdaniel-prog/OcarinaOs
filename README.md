# OcarinaOs

A hybrid kernel OS that natively runs **Linux (ELF)**, **Windows (PE)**, and **macOS (Mach-O)** binaries from a single kernel — no emulation, no virtual machines — with a graphical desktop environment.

---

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
  ├── Desktop          – dark background, dot grid, bottom taskbar with app buttons
  ├── Window Manager   – up to 16 windows, title bar, close button, drag by title bar
  ├── Terminal window  – 70×32 char grid, per-char colour, scroll, kshell inside
  └── Built-in apps    – Terminal info, File Manager, Text Editor, System Info
```

---

## Phase Status

| # | Phase | Description | Status |
|---|-------|-------------|--------|
| 1 | **Bootloader + PMM** | Limine UEFI/BIOS boot, COM1 serial, bitmap PMM | ✅ Done |
| 2 | **VMM + IDT + Scheduler** | 4-level paging, GDT/TSS, PIT 100 Hz, round-robin scheduler, NASM context switch | ✅ Done |
| 3 | **Linux Personality** | ELF64 loader, ~35 Linux syscalls, SYSCALL/SYSRET via LSTAR MSR, ring-3 via IRETQ | ✅ Done |
| 4 | **Windows Personality** | PE64 loader, NT syscall routing, NtWriteFile, NtTerminateProcess, NtClose | ✅ Done |
| 5 | **VFS + IPC Bridge** | vnode abstraction, ramfs/devfs/procfs, NtCreateFile/NtReadFile, sys_open→VFS | ✅ Done |
| 6 | **macOS Personality** | Mach-O loader (LC_SEGMENT_64/LC_UNIXTHREAD/LC_MAIN), BSD + Mach trap dispatch | ✅ Done |
| 7 | **Framebuffer console** | 32 bpp text console, 8×8 font, color/scroll, boot banner | ✅ Done |
| 7b | **Interactive kernel shell** | Ring-0 kshell: help/ps/mem/uptime/echo/mouse/gfxdemo/win/reboot/bios/shutdown | ✅ Done |
| 8 | **PS/2 mouse + 2D graphics** | IRQ12 driver, 3-byte packets, software arrow cursor, gfx_fill_rect/draw_rect/hline | ✅ Done |
| 9 | **Heap + Window Manager** | 2 MB first-fit heap (kmalloc/kfree), WM with 16 windows, title bar, close button | ✅ Done |
| 10 | **Window dragging** | Mouse move handler, drag by title bar, boundary clamping, WM `on_draw` callback | ✅ Done |
| 11 | **Desktop environment** | Silent boot, graphical splash (F2→BIOS), dark desktop, taskbar, terminal window | ✅ Done |
| 12 | **App launcher / taskbar** | 4 built-in apps (Terminal, File Manager, Text Editor, SysInfo), clickable taskbar buttons | ✅ Done |
| 13 | **Keyboard layout system** | US/HU/DE/FR layouts, AltGr support, runtime `setlang`, global F2→BIOS via IRQ callback | ✅ Done |
| 14 | Compositor / Z-ordering | Proper window stack, minimize/maximize, window resize | ⏳ Next |
| 15 | Network stack | virtio-net or e1000 driver, TCP/IP, HTTP | ⏳ Planned |
| 16 | Full glibc / POSIX layer | Dynamic linking, more syscalls, shared libraries | ⏳ Planned |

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
- **PS/2 keyboard** — IRQ1, scancode set 1, ring buffer, AltGr tracking, extended key prefix (0xE0), F1–F12 codes
- **Keyboard layouts** — US QWERTY, HU 101, DE QWERTZ, FR AZERTY; switchable at runtime via `setlang`
- **F2 → BIOS** — global IRQ-driven callback (`kbd_f2_callback = firmware_enter_setup`); works from splash, desktop, and shell at any time
- **PS/2 mouse** — IRQ12, 3-byte packets, signed 9-bit deltas, Y-inversion, absolute pos tracking
- **Framebuffer** — Limine 32 bpp linear, 8×8 bitmap font (9×9 cell), color, scroll, silent/hook mode
- **EFI firmware entry** — `OsIndications` variable via EFI RuntimeServices → warm reset to BIOS UI
- **ACPI shutdown** — port 0x604 fallback for QEMU

### Kernel Core
- **Heap** — 2 MB BSS array, first-fit free-list, `kmalloc`/`kfree` with coalescing
- **Scheduler** — round-robin, per-process pagemap switch, `PERSONALITY_KERNEL/LINUX/WINDOWS/MACOS`
- **VFS** — vnode/ops abstraction, mount table, path resolution
- **ramfs** — in-memory root `/`, hosts `/dev` and `/proc`
- **devfs** — `/dev/null`, `/dev/zero`, `/dev/serial`
- **procfs** — `/proc/version`, `/proc/self/status`
- **IPC bridge** — `ipc_fd_to_handle` / `ipc_handle_to_fd`, vnode-backed shared file objects

### Personalities (all run concurrently in the same scheduler)
- **Linux** — ELF64 loader, ~35 syscalls (write/read/mmap/brk/exit/open/arch_prctl/uname/…), `hello` binary prints via `write(1,...)`
- **Windows** — PE64 loader, NT syscalls (NtWriteFile/NtTerminateProcess/NtClose/NtCreateFile/NtReadFile), `wintest.exe` works
- **macOS** — Mach-O loader, BSD table (write/exit/read/getpid/open/close) + Mach traps (task_self/thread_self/mach_msg), `mactest` works

### Graphics & Desktop
- **gfx layer** — `gfx_fill_rect`, `gfx_draw_rect`, `gfx_hline`, `gfx_vline`, `gfx_put_pixel`
- **Software cursor** — 12×19 px arrow bitmap, saves/restores background, follows mouse in real time
- **Window Manager** — up to 16 `kmalloc`'d windows, title bar, close button (×), focus, `on_draw` callback
- **Window dragging** — click+hold title bar → drag; position clamped to screen bounds
- **Boot splash** — graphical panel on black bg, dot grid, bold "OcarinaOs", PCI device list, animated progress bar, **F2 → firmware setup**
- **Desktop** — dark navy bg with dot grid, watermark, 28 px taskbar with 5 clickable buttons
- **Taskbar** — OcarinaOs logo button + Terminal / Files / Editor / SysInfo app launchers
- **Terminal window** — 70×32 char grid inside a WM window; per-char colour, backspace, scroll, `\f` clear; repaints after drag via `on_draw` callback
- **kshell** — all output routed to terminal via `fb_char_hook`; full command set including VFS, layout switching, neofetch

### Built-in Applications
- **Terminal info** — uptime, heap usage, thread list with personality labels
- **File Manager** — lists `/` ramfs contents, directory/file indicators, selection highlight
- **Text Editor** — loads files from ramfs (default `/boot.log`), line-numbered view
- **System Info** — neofetch-style panel: OS, kernel, personalities, uptime, heap, PCI count, colour palette

---

## Directory Structure

```
OcarinaOs/
├── boot/                        – Limine config
├── hal/                         – Hardware Abstraction Layer
│   ├── serial.c/h               – COM1 debug (mirrors to terminal in desktop mode)
│   ├── fb.c/h                   – 32bpp framebuffer console + silent/hook APIs
│   ├── gfx.c/h                  – 2D drawing primitives + software cursor
│   ├── kbd.c/h                  – PS/2 keyboard (IRQ1), AltGr, F2 callback, F1–F12
│   ├── kbd_layout.c/h           – Keyboard layout tables (US/HU/DE/FR) + runtime switching
│   ├── mouse.c/h                – PS/2 mouse (IRQ12), button + move callbacks
│   ├── firmware.c/h             – EFI firmware setup entry + ACPI shutdown
│   ├── idt.c/h                  – IDT + PIC remap
│   ├── irq.asm                  – Raw NASM IRQ handlers (irq0=PIT, irq1=KBD, irq12=mouse)
│   ├── pit.c/h                  – PIT 100 Hz timer
│   ├── gdt.c/h                  – GDT with ring-3 + TSS
│   ├── syscall.asm              – SYSCALL entry stub + linux_enter_userspace (IRETQ)
│   └── limine_requests.c/h      – Limine protocol requests (memmap/HHDM/fb/modules/EFI ST)
├── kernel/
│   ├── core/main.c              – kmain: all subsystem init, silent fb, boot_flow thread
│   ├── mm/
│   │   ├── pmm.c/h              – Physical page bitmap allocator
│   │   ├── vmm.c/h              – Virtual memory, 4-level paging
│   │   └── heap.c/h             – 2 MB first-fit kernel heap (kmalloc/kfree)
│   ├── sched/
│   │   ├── process.h            – PCB + TCB + personality_t
│   │   ├── sched.c/h            – Round-robin scheduler
│   │   └── context_switch.asm   – Callee-saved context switch
│   ├── linux/                   – Linux personality (ELF + ~35 syscalls)
│   ├── windows/                 – Windows personality (PE64 + NT syscalls)
│   ├── macos/                   – macOS personality (Mach-O + BSD/Mach syscalls)
│   ├── vfs/                     – VFS core + ramfs + devfs + procfs
│   ├── ipc/                     – fd ↔ HANDLE IPC bridge
│   ├── wm/
│   │   └── wm.c/h               – Window manager (open/close/focus/drag/on_draw)
│   ├── shell/
│   │   └── kshell.c/h           – Interactive kernel shell (ring-0)
│   ├── boot/
│   │   └── boot_flow.c/h        – Splash screen + PCI scan + F2 BIOS + desktop launch
│   └── desktop/
│       ├── desktop.c/h          – Desktop bg + taskbar + mouse click handler
│       ├── terminal.c/h         – Terminal widget (70×32, per-char colour, WM window)
│       └── apps.c/h             – Built-in apps: Terminal, File Manager, Text Editor, SysInfo
├── userspace/
│   ├── hello.asm                – Linux ELF64 test (write + exit)
│   ├── wintest.asm              – Windows PE64 test (NtWriteFile + NtTerminateProcess)
│   └── mactest.asm              – macOS Mach-O test (BSD write + exit)
├── tools/limine/                – Limine bootloader binaries
├── kernel/linker.ld             – Higher-half kernel linker script (-2 GB)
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

**Run headless + capture serial (PowerShell):**
```powershell
cd "b:\codes\OcarinaOs"
& "C:\Program Files\qemu\qemu-system-x86_64.exe" -cdrom ocarina.iso -m 256M `
    -serial file:serial.log -no-reboot -no-shutdown -display none &
Start-Sleep 8; Get-Content serial.log
```

---

## Boot Flow

```
Power on
  └── Limine BIOS/UEFI bootloader
        └── kmain()
              ├── fb_set_silent(1)        ← screen stays black during init
              ├── fb_init / gfx / kbd / mouse / heap / wm / sched / VFS …
              ├── kbd_f2_callback = firmware_enter_setup  ← F2 active from here on
              ├── Linux + Windows + macOS userspace threads queued
              └── boot_flow thread starts
                    ├── Draw splash screen + PCI scan
                    ├── Animate progress bar  ← F2 enters firmware setup at any time
                    └── desktop_start()
                          ├── Draw desktop background + taskbar
                          ├── wm_open("Terminal")   ← 70×32 terminal window
                          ├── fb_set_char_hook(term_putc)
                          ├── mouse_set_click_cb → taskbar button handler
                          └── kshell_run()          ← prompt inside terminal window
```

---

## Shell Commands

| Command | Description |
|---------|-------------|
| `help` | List all commands |
| `clear` | Clear terminal |
| `version` | OS version + active keyboard layout |
| `ps` | List running threads (TID / PID / personality / state) |
| `uptime` | Ticks since boot |
| `echo <text>` | Print text |
| `mouse` | Current mouse X/Y/buttons |
| `gfxdemo` | Draw graphics demo (colored stripes, mock windows) |
| `mem` | Heap usage in KB |
| `win open <title>` | Open a new window |
| `win list` | List open windows |
| `win close <id>` | Close a window |
| `ls [path]` | List directory contents |
| `cat <path>` | Print file contents |
| `pwd` | Print working directory |
| `whoami` | Print current user |
| `uname` | Print OS info |
| `mkdir <name>` | Create directory in ramfs |
| `touch <name>` | Create empty file in ramfs |
| `rm <name>` | Remove file/directory from ramfs |
| `write <name> <content>` | Write file to ramfs |
| `neofetch` | Neofetch-style system info panel |
| `setlang <id>` | Switch keyboard layout: `us` `hu` `de` `fr` |
| `layouts` | List available keyboard layouts |
| `bios` | Reboot into firmware setup (UEFI) |
| `shutdown` | Power off (EFI / ACPI) |
| `reboot` | Warm reboot via KBC reset line |

---

## Keyboard Layouts

| ID | Name | Notable keys |
|----|------|-------------|
| `us` | US QWERTY | Standard US 101/104 |
| `hu` | HU 101 | QWERTZ, ő ű á é í ó ö ü, AltGr: `~ { [ ] } \ @ \|` |
| `de` | DE QWERTZ | QWERTZ, ä ö ü ß, AltGr: `@ { [ ] } \ €` |
| `fr` | FR AZERTY | AZERTY, accented number row, AltGr: `~ # { [ | \ @ ] }` |

Switch at runtime with `setlang hu` (takes effect immediately, no reboot needed).

**F2** is handled via a global IRQ callback (`kbd_f2_callback`) registered at boot — pressing F2 enters firmware setup from anywhere: splash screen, desktop, or shell.

---

## Tech Stack

| Component | Language / Tool |
|-----------|----------------|
| HAL assembly | NASM (elf64) |
| Kernel core | C11 — `x86_64-linux-gnu-gcc` |
| Personality layers | C (Rust planned for phase 16+) |
| Userspace test binaries | NASM flat-bin |
| Build system | GNU Make |
| Bootloader | Limine v8 (UEFI + BIOS) |
| Emulator | QEMU x86_64 |

---

## Final Vision

OcarinaOs aims to be a full modern OS that:

- **Runs Linux, Windows, and macOS apps natively** — no VM, no emulation overhead
- **Full POSIX + Win32 + Darwin ABI** — apps just work without recompilation
- **Modern GUI desktop** — compositor, app launcher, file manager, settings
- **Gaming** — anti-cheat compatible via signed driver model + Secure Boot attestation
- **Server mode** — headless, SSH, containers, POSIX shell
- **App permission system** — macOS-style prompts for every resource access
- **Security** — signed kernel modules, capability-based permissions, sandboxed apps
- **Dev tools** — C/C++/Python/Rust compiler, terminal emulator, code editor

---

## References

- [Limine Boot Protocol](https://github.com/limine-bootloader/limine)
- [OSDev Wiki](https://wiki.osdev.org)
- [Linux kernel](https://github.com/torvalds/linux) — syscall ABI reference
- [ReactOS](https://github.com/reactos/reactos) — NT implementation reference
- [WSL1 architecture](https://learn.microsoft.com/en-us/archive/blogs/wsl/) — dual-personality precedent
- [xkeyboard-config](https://gitlab.freedesktop.org/xkeyboard-config/xkeyboard-config) — keyboard layout reference
- Mach microkernel design papers