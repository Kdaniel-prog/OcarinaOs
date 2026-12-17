# Wayland compositor, setup and shell (U1 plan, owner 2026-12-16)

The owner rejected the old desktop and setup wizard (2026-12-16): they are replaced by a new stack drawn like the
mockups in [design/](design/) (`setup-*-mockup.png` first, then `desktop-mockup.png`, the Start menu, File Explorer,
the terminal). The new compositor replaced the old one on 2026-12-17; the old compositor (private `proto.h`
protocol), its setup wizard and terminal, the in-kernel `kernel/wayland/` server and the kernel pointer were deleted. `ocarina-install` stays: the setup's Disk
and Install pages drive it.

## Stack
| Part | Where | Built on |
|------|-------|----------|
| Compositor | `distribution/desktop/wayland_compositor/` | upstream **libwayland-server** (protocol, fd passing), **pixman** (composition), **libxkbcommon** (keymaps) |
| UI toolkit for our clients | `distribution/desktop/toolkit/` (`libocarina-toolkit.so.0`) | **libwayland-client**, pixman, **FreeType** + **HarfBuzz** (Inter text at any size), **nanosvg** (icons), the design tokens of `design/mockups.css` |
| Setup wizard | `distribution/desktop/setup_wizard/` | toolkit; the 14 pages of `design/setup-*-mockup.png` |
| Shell | `distribution/desktop/shell/` | toolkit; taskbar, Start, notifications, File Explorer, terminal (after the setup) |

All are ordinary glibc programs. The libraries come from the Ubuntu 24.04 packages of the build host, like glibc,
and are loaded as `lib:` boot modules; each gets a [CREDITS](../CREDITS.md) row. HarfBuzz is the exception: Ubuntu's
build pulls in glib, pcre2 and graphite2 (2.1 MB more), so we build its single-file amalgamation without them.

## Toolkit
`distribution/desktop/toolkit/`, public API in `toolkit.h`. One shared library for the setup, the shell and our apps.
It runs on one thread (HarfBuzz is built with `HB_NO_MT`, so it needs no libstdc++).
- **Window** (`window.c`): a `wl_display` connection, an `xdg_toplevel` (optionally fullscreen), two `wl_shm` buffers
  (premultiplied ARGB8888) in one memfd. A frame is drawn only after input or a state change, and only after the
  compositor showed the last one (frame callback) and released a buffer. The loop `poll`s the display socket and the
  key-repeat timerfd: idle means no wake-ups.
- **Scale:** widgets work in logical pixels; Standard is 1.0, **Large 1.25 (the default)**, Extra large 1.5
  ([ui-design.md](ui-design.md#accessibility-friendly-for-older-users-owner-2026-12-12)). A fullscreen window lowers
  the scale (never below 1.0) until 1280 logical pixels fit, the width the mockups need. Text, icons and hit targets
  scale together.
- **Interaction** (`interaction.c`, immediate mode): every widget records a hit region while it draws; pointer events
  are tested against the last frame's regions (at most 128, scanned from the top) and only a change of the hovered
  region redraws. A press and release on the same region activates it. Tab and Shift+Tab move the keyboard focus
  over focusable regions, Enter and Space activate the focused one, the focus ring shows only after keyboard use (like
  Windows). Typed text goes to a focused text field; other keys go to the application's `key` handler. The wheel moves
  the offset of the scrollable region under the pointer. Keys repeat from a timerfd at the compositor's rate.
- **Shapes** (`draw.c`): rounded boxes are four corner quarters of a cached anti-aliased circle (or ring) mask, coverage
  from each pixel centre's distance to the arc, plus plain rectangles. Linear gradients take CSS angles; radial ones
  are ellipses (a pixman transform squeezes the circle).
- **Wallpaper:** "Aurora Tide" of `design/mockups.css` (one linear and three radial gradients), rendered once per size
  into an image and copied after that.
- **Text** (`text.c`): Inter (`InterVariable.ttf`; the `wght` axis gives weights 400 to 700 and the `opsz` axis
  follows the size, like CSS `font-optical-sizing`). HarfBuzz shapes, FreeType rasterizes (light hinting), glyphs live
  in a `pixman_glyph_cache_t` keyed by size, weight and glyph id and are drawn with `pixman_composite_glyphs_no_mask`.
  Lines wrap greedily at spaces. `keycap.c` draws running text with keycaps ("Press [Space]").
- **Icons** (`icon.c`): the Fluent SVGs that the sources name are packed by `tools/pack_icons.py` into
  `/usr/share/ocarina/icons.pack` (sorted names, found by binary search) and rasterized at run time by nanosvg at the
  size the scale asks for, then cached in a hash table keyed by name, size and colour. Glyph icons (`_regular`,
  `_filled`) are recoloured. The compositor uses the same code for its pointer (`ic_fluent_cursor_24_filled` over
  `ic_fluent_cursor_24_regular`, 32 px).
- **Images** (`image.c`): raw premultiplied ARGB files made at build time (`tools/make_logo_image.py` writes the logo
  tile), scaled by pixman with a separable convolution when they shrink.
- **Widgets** (`widget.c`): buttons (standard, accent, subtle) and text fields. Pages draw their own list rows from
  `toolkit_region` and `toolkit_draw_focus_ring`.
- **Read aloud:** planned: widgets get an accessible name and role, so the read-aloud key (Ctrl+Alt+R) can speak the
  page once the voice service exists ([ui-design.md](ui-design.md)).

## Compositor
- Socket `$XDG_RUNTIME_DIR/wayland-0`; globals `wl_compositor`, `wl_subcompositor`, `wl_shm` (ARGB8888, XRGB8888),
  `wl_output`, `wl_seat` (pointer, keyboard with an xkb keymap in a memfd), `xdg_wm_base`; then `zwlr_layer_shell_v1`
  for the taskbar and `zwp_linux_dmabuf_v1` for Mesa clients.
- Output: `/dev/fb0` through the fbdev ioctls; the frame is composed in a shadow image and only damaged regions are
  copied out. DRM/KMS on `/dev/dri/card0` (two dumb buffers, page flip on vblank) comes next.
- Input: every keyboard and pointer in `/dev/input/` (`EVIOCGBIT`: relative or absolute axes, or the key `KEY_A`),
  handled by event type (relative and absolute motion, buttons, wheel, keys), so mice and tablets need no sorting;
  libinput later. The ACPI power button and the lid switch stay unopened: the kernel powers off on the power button
  when no program reads it ([drivers/platform.md](drivers/platform.md)).
- Keymaps: `tools/compile_keymap.c` (host, libxkbcommon) writes the full keymap of a layout at build time
  (`/usr/share/ocarina/keymaps/<layout>.xkb`, about 64 KiB each), so the image carries no xkb data directory. The
  compositor sends it to clients in a memfd.
- It draws the pointer itself; the kernel draws nothing on the screen once the splash is gone.
- Idle means no work: one `epoll` loop, redraw only damaged regions on a client commit or an input event, frame
  callbacks only after a flip.
- `display=yes` service, so it starts after the boot splash has left the screen ([init.md](init.md#boot-splash)).

## Build
`distribution/wayland.mk` builds everything with the host `gcc` into `build/wayland/`: the xdg-shell glue from
`wayland-scanner`, `ocarina-compositor`, `libocarina-toolkit.so.0`, `ocarina-setup`, `wayland_test`, `us.xkb` from
`tools/compile_keymap.c`, the icon pack and the logo image. HarfBuzz 15.2.0 and Inter 4.1 are release downloads,
checked by sha256 and unpacked into the ignored `third_party/harfbuzz/` and `third_party/inter/` by
`tools/fetch_release.sh` (cached in `~/.cache/ocarina-os/releases`). The build host needs `libwayland-dev`,
`wayland-protocols`, `libpixman-1-dev`, `libxkbcommon-dev` and `libfreetype-dev` (Ubuntu 24.04 packages) and `g++`.
The release ISO carries `/usr/bin/ocarina-compositor` (it tells init it is ready once its socket listens, `ready=notify` in
[init.md](init.md)), `/usr/bin/ocarina-setup` (the `setup` service, `after=compositor`), the toolkit and its libraries as `lib:` boot modules, the font,
the keymap, the icon pack, the logo, and the licence texts of the icons, the font and HarfBuzz in
`/usr/share/licenses/` (files on the ISO, not modules). `make iso-wayland-test` adds the test client as a service
(`ocarina-wayland-test.iso`), which `make test` step 29 boots ([testing.md](testing.md)).

## Status
Compositor: `distribution/desktop/wayland_compositor/` (`main.c`, `output.c`, `surface.c`, `xdg_shell.c`, `seat.c`;
`wl_compositor` 5, `wl_shm`, `wl_output` 4, `wl_seat` 7, `xdg_wm_base` 2 with toplevels, fullscreen and interactive
move; popups are dismissed at once). `distribution/userspace/wayland_test/` is the boot check: an upstream
libwayland-client window that must get a configure, a frame callback, keyboard focus and the keymap.

Setup wizard: page 1 (welcome and language: search, scrolling list, arrow keys, mouse) is done and checked by
`make test` step 2; pages 2 to 14 are next ([backlog.md](backlog.md), UI-1).

The kernel has `signalfd` (libwayland's `wl_event_loop_add_signal`) and memfd seals, which the keymap memfd uses
([linux-abi.md](linux-abi.md#signalfd)).

## Order of work
1. Compositor skeleton: globals above, shm windows, xdg-shell toplevels, pointer and keyboard; a boot check that an
   upstream Wayland client (`weston-simple-shm` or our test client) shows a window.
2. ✅ 2026-12-17: toolkit: window, input and focus, shapes, gradients, wallpaper, text (Inter), icons, images, buttons,
   text fields, keycaps. Further controls (checkboxes, radio buttons, dropdowns, toggles) come with the pages that need them.
3. Setup pages 1–14 (page 1 ✅ 2026-12-17) with real actions (language, text size and voice, keyboard, time zone, date, network, disk and
   install through `ocarina-install`, account, privacy, apps, summary). Every state, click, key and touch works.
4. ✅ 2026-12-17: the old compositor, setup, terminal, `proto.h`, `kernel/wayland/` and the kernel cursor are deleted;
   `make test` steps 2, 3, 23 and 27 check the new compositor.
5. Shell: wallpaper, taskbar, Start menu, File Explorer, terminal, notifications, like `design/desktop-mockup.png`.
