---
name: os-architecture
description: OcarinaOs architecture rules — own kernel + Linux/NT ABIs, userspace Wayland compositor, Windows 11-style shell, Wine/Proton game layer, networking, package manager. Load before designing or adding any subsystem, driver, syscall, app or UI component, or when deciding where code belongs.
---

# OcarinaOs architecture

Read these before you design anything:
- `docs/architecture.md`: layers, layer rules, subsystems, the Chrome bring-up checklist
- `docs/ui-design.md`: design tokens, shell components, rendering rules
- `docs/roadmap.md`: which phase we are in. Don't build later-phase features before their foundations exist.

## Rules you must not break
1. **Own kernel, foreign ABIs.** We implement the Linux syscall ABI (primary), the NT ABI and Mach/BSD exactly as their
   specs define them. Struct layouts, errno values and ioctl numbers must match Linux exactly. Check the Linux man pages
   and kernel UAPI headers, never guess.
2. **No GUI in the kernel.** The kernel exposes devices: DRM/KMS on `/dev/dri/card0`, evdev, shm, sockets. All drawing
   happens in userspace.
3. **The compositor speaks real Wayland** (xdg-shell, wl_shm, wl_seat, then linux-dmabuf). Don't extend the old custom
   protocol (`distribution/userspace/compositor/proto.h`) or the in-kernel `kernel/wayland/` server. Migrate them, then delete them.
4. **Windows software runs through the Ocarina Game Layer** (Wine + DXVK + VKD3D-Proton) on the Linux ABI.
   The native NT personality is only for small PE tools. Don't grow a Win32 rewrite.
5. **Reuse unmodified upstream userspace** (glibc, Mesa, Wine, SDL, Chrome) wherever possible. If a program fails,
   fix our ABI, not the program.
6. **Device interfaces copy Linux** so Mesa, libinput and SDL work without changes.
7. **Licensing:** bundle only redistributable software. Chrome and Steam are downloaded from their vendors by the package
   manager. No Microsoft brand assets in the UI. Icons come only from ready-made CC0 or MIT sets (Fluent UI System Icons first), never drawn by us; the UI must
   match the mockups in `docs/design/` and be friendly for older users: large text, large icons, read aloud
   (see `docs/ui-design.md`).
8. **Resource budget:** idle means no work. Use wait queues, `hlt` and damage-based redraw. Allocate lazily and share pages.

## When adding something
| Adding | Location | Also do |
|--------|----------|---------|
| Linux syscall | `kernel/compatibility/linux/` | match man page semantics and errno; test with a static test ELF |
| Driver | `kernel/hal/<bus or class>/` | expose it through a Linux-compatible `/dev` node |
| Filesystem | `kernel/vfs/<name>/` | Rust preferred for new parsers (`docs/research/language-choice.md`) |
| Shell app / UI component | `distribution/userspace/shell/<app>/` | follow `docs/ui-design.md` tokens, Wayland client |
| Design change | update `docs/architecture.md` or `docs/ui-design.md` **first**, then the code |

Also follow the `clean-code` skill: full names, no dead code, one-line comments, docs review, no garbage.
