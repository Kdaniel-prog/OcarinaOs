---
name: os-architecture
description: OcarinaOs architecture rules — own kernel + Linux/NT ABIs, userspace Wayland compositor, Windows 11-style shell, Wine/Proton game layer, networking, package manager. Load before designing or adding any subsystem, driver, syscall, app or UI component, or when deciding where code belongs.
---

# OcarinaOs architecture

Read these before you design anything:
- `docs/architecture.md`: the layer model (applications, compatibility, graphics, desktop, kernel interfaces, kernel core,
  drivers, hardware access), layer rules, subsystems, the Chrome bring-up checklist
- `docs/desktop/ui-design.md`: design tokens, shell components, rendering rules
- `docs/roadmap.md`: which phase we are in. Don't build later-phase features before their foundations exist.

## Rules you must not break
1. **Own kernel, foreign ABIs.** We implement the Linux syscall ABI exactly as its spec defines it; the small NT
   personality only runs PE tests, and macOS programs go through Darling in userspace (MACAPP-1), never new Mach code. Struct layouts, errno values and ioctl numbers must match Linux exactly. Check the Linux man pages
   and kernel UAPI headers, never guess.
2. **No GUI in the kernel.** The kernel exposes devices: DRM/KMS on `/dev/dri/card0`, evdev, shm, sockets. All drawing
   happens in userspace.
3. **The compositor speaks real Wayland** (xdg-shell, wl_shm, wl_seat, then linux-dmabuf): `distribution/desktop/wayland_compositor/`
   on upstream libwayland-server. Every UI program is an ordinary Wayland client; never invent a private protocol.
4. **Windows software runs through the Ocarina Game Layer** (Wine + DXVK + VKD3D-Proton) on the Linux ABI.
   The native NT personality is only for small PE tools. Don't grow a Win32 rewrite.
5. **Reuse unmodified upstream userspace** (glibc, Mesa, Wine, SDL, Chrome) wherever possible. If a program fails,
   fix our ABI, not the program.
6. **Device interfaces copy Linux** so Mesa, libinput and SDL work without changes.
7. **Licensing:** bundle only redistributable software. Chrome and Steam are downloaded from their vendors by the package
   manager. No Microsoft brand assets in the UI. Icons come only from ready-made CC0 or MIT sets (Fluent UI System Icons first), never drawn by us; the UI must
   match the mockups in `docs/design/` and be friendly for older users: large text, large icons, read aloud
   (see `docs/desktop/ui-design.md`).
8. **Every CPU works at once.** New kernel code takes its own fine-grained lock (or none), never the global kernel lock;
   the lock is being removed (KLOCK-1 in `docs/kernel/scheduler.md`).
9. **Resource budget:** idle means no work. Use wait queues, `hlt` and damage-based redraw. Allocate lazily and share pages.
10. **One folder per logical element (owner, 2026-12-18).** Every protocol, driver, filesystem or feature gets its own
   folder inside its subsystem's folder, at every depth (`kernel/net/ipv4/dhcp/`, `kernel/drivers/network/intel/e1000e/`);
   only the subsystem's core stays at the top. See the `clean-code` skill, section 4.

## When adding something
| Adding | Location | Also do |
|--------|----------|---------|
| Linux syscall | `kernel/compatibility/linux/<area>/<element>/` (process/credentials, file/pipe, network/unix, …) | match man page semantics and errno; test with a static test ELF |
| Driver | `kernel/drivers/<class>/<driver>/` (`storage/nvme/`, `network/intel/igc/`, `usb/hid/`, …) | expose it through a Linux-compatible `/dev` node |
| Filesystem | `kernel/vfs/disk_filesystems/<name>/` or `kernel/vfs/pseudo_filesystems/<name>/` | Rust preferred for new parsers (`docs/research/language-choice.md`) |
| Network protocol | `kernel/net/<family>/<protocol>/` (`ipv4/dhcp/`, `ipv6/icmpv6/`) | RFC behaviour, a smoke-test check |
| Shell app / UI component | `distribution/desktop/shell/<app>/` | follow `docs/desktop/ui-design.md` tokens, Wayland client |
| Design change | update `docs/architecture.md` or `docs/desktop/ui-design.md` **first**, then the code |

Also follow the `clean-code` skill: full names, no dead code, one-line comments, docs review, no garbage.
