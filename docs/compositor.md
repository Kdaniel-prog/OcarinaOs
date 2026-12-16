# Wayland compositor, setup and shell (U1 plan, owner 2026-12-16)

The owner rejected the old desktop and setup wizard (2026-12-16): they are replaced by a new stack drawn like the
mockups in [design/](design/) (`setup-*-mockup.png` first, then `desktop-mockup.png`, the Start menu, File Explorer,
the terminal). The old `distribution/desktop/compositor/` (private `proto.h` protocol), `setup/` and the in-kernel
`kernel/wayland/` server are deleted once the new compositor and setup boot. `ocarina-install` stays: the setup's Disk
and Install pages drive it.

## Stack
| Part | Where | Built on |
|------|-------|----------|
| Compositor | `distribution/desktop/wayland_compositor/` | upstream **libwayland-server** (protocol, fd passing), **pixman** (composition), **libxkbcommon** (keymaps) |
| UI toolkit for our clients | `distribution/userspace/toolkit/` | **libwayland-client**, pixman, **FreeType** + **HarfBuzz** (Inter text at any size), the design tokens of `design/mockups.css` |
| Setup wizard | `distribution/desktop/setup_wizard/` | toolkit; the 14 pages of `design/setup-*-mockup.png` |
| Shell | `distribution/userspace/shell/` | toolkit; taskbar, Start, notifications, File Explorer, terminal (after the setup) |

All are ordinary glibc programs. The libraries come from the Ubuntu 24.04 packages of the build host, like glibc,
and are loaded as `lib:` boot modules; each gets a [CREDITS](../CREDITS.md) row. Icons are the Fluent UI System Icons
in `design/icons/`, rasterized at build time to premultiplied ARGB at each size the UI uses (no SVG code at run time).

## Compositor
- Socket `$XDG_RUNTIME_DIR/wayland-0`; globals `wl_compositor`, `wl_subcompositor`, `wl_shm` (ARGB8888, XRGB8888),
  `wl_output`, `wl_seat` (pointer, keyboard with an xkb keymap in a memfd), `xdg_wm_base`; then `zwlr_layer_shell_v1`
  for the taskbar and `zwp_linux_dmabuf_v1` for Mesa clients.
- Output: `/dev/fb0` through the fbdev ioctls; the frame is composed in a shadow image and only damaged regions are
  copied out. DRM/KMS on `/dev/dri/card0` (two dumb buffers, page flip on vblank) comes next.
- Input: every `/dev/input/event*`, handled by event type (relative and absolute motion, buttons, wheel, keys), so
  keyboards, mice and tablets need no sorting; libinput later.
- Keymaps: `tools/compile_keymap.c` (host, libxkbcommon) writes the full keymap of a layout at build time
  (`/usr/share/ocarina/keymaps/<layout>.xkb`, about 64 KiB each), so the image carries no xkb data directory. The
  compositor sends it to clients in a memfd.
- It draws the pointer itself, so the kernel `software_cursor.c` (REV-19) is deleted with the old compositor.
- Idle means no work: one `epoll` loop, redraw only damaged regions on a client commit or an input event, frame
  callbacks only after a flip.
- `display=yes` service, so it starts after the boot splash has left the screen ([init.md](init.md#boot-splash)).

## Status
Step 1 code: `distribution/desktop/wayland_compositor/` (`main.c`, `output.c`, `surface.c`, `xdg_shell.c`, `seat.c`;
`wl_compositor` 5, `wl_shm`, `wl_output` 4, `wl_seat` 7, `xdg_wm_base` 2 with toplevels and interactive move; popups are
dismissed at once). `distribution/userspace/wayland_test/` is the boot check: an upstream libwayland-client window that
must get a configure, a frame callback, keyboard focus and the keymap. Runtime libraries from the build host:
`libwayland-server.so.0`, `libwayland-client.so.0`, `libffi.so.8`, `libpixman-1.so.0`, `libxkbcommon.so.0`.

The kernel has `signalfd` (libwayland's `wl_event_loop_add_signal`) and memfd seals, which the keymap memfd uses
([linux-abi.md](linux-abi.md#signalfd)).

## Order of work
1. Compositor skeleton: globals above, shm windows, xdg-shell toplevels, pointer and keyboard; a boot check that an
   upstream Wayland client (`weston-simple-shm` or our test client) shows a window.
2. Toolkit: text (Inter), icons, the controls of the mockups (buttons, list rows, search box, steps sidebar).
3. Setup pages 1–14 with real actions (language, text size and voice, keyboard, time zone, date, network, disk and
   install through `ocarina-install`, account, privacy, apps, summary). Every state, click, key and touch works.
4. Delete the old compositor, setup, `proto.h`, `kernel/wayland/`, the kernel cursor; update `make test` step 2.
5. Shell: wallpaper, taskbar, Start menu, File Explorer, terminal, notifications, like `design/desktop-mockup.png`.
