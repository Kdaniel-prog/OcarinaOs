# Wayland compositor, setup and shell (U1 plan, owner 2026-12-16)

The owner rejected the old desktop and setup wizard (2026-12-16): they are replaced by a new stack drawn like the
mockups in [design/](../design) (`setup-*-mockup.png` first, then `desktop-mockup.png`, the Start menu, File Explorer,
the terminal). The new compositor replaced the old one on 2026-12-17; the old compositor (private `proto.h`
protocol), its setup wizard and terminal, the in-kernel `kernel/wayland/` server and the kernel pointer were deleted. `ocarina-install` stays: the setup's Disk
and Install pages drive it.

## Stack
| Part | Where | Built on |
|------|-------|----------|
| Compositor | `distribution/desktop/wayland_compositor/` | upstream **libwayland-server** (protocol, fd passing), **pixman** (composition), **libxkbcommon** (keymaps) |
| UI toolkit for our clients | `distribution/desktop/toolkit/` (`libocarina-toolkit.so.0`) | **libwayland-client**, pixman, **FreeType** + **HarfBuzz** (Inter text at any size), **nanosvg** (icons), the design tokens of `design/mockups.css` |
| Setup wizard | `distribution/desktop/setup_wizard/` | toolkit; the 14 pages of `design/setup-*-mockup.png` ([setup-wizard.md](setup-wizard.md)) |
| Shell | `distribution/desktop/shell/`, `file_explorer/`, `settings/`, `task_manager/` | toolkit; desktop icons, taskbar, Start, File Explorer, Settings, Task Manager ([shell.md](shell.md)) |

All are ordinary glibc programs. The libraries come from the Ubuntu 24.04 packages of the build host, like glibc,
and are loaded as `lib:` boot modules; each gets a [CREDITS](../../CREDITS.md) row. HarfBuzz is the exception: Ubuntu's
build pulls in glib, pcre2 and graphite2 (2.1 MB more), so we build its single-file amalgamation without them.

## Toolkit
`distribution/desktop/toolkit/`, public API in `toolkit.h`. One shared library for the setup, the shell and our apps.
It runs on one thread (HarfBuzz is built with `HB_NO_MT`, so it needs no libstdc++).
- **Window** (`window.c`): a `wl_display` connection, an `xdg_toplevel` (optionally fullscreen), two `wl_shm` buffers
  (premultiplied ARGB8888) in one memfd. A frame is drawn only after input or a state change, and only after the
  compositor showed the last one (frame callback) and released a buffer. The loop `poll`s the display socket and the
  key-repeat timerfd: idle means no wake-ups.
- <a id="damage"></a>**Damage** (`window.c`, `interaction.c`): a frame repaints the whole window only when something asked
  for it (a key, a click, a scroll, a source, a timer, a resize). When only the hovered region changes, the frame repaints
  the region left and the region entered (2 logical pixels wider, for outlines): the drawing runs clipped to them, and
  only those rectangles go to `wl_surface_damage_buffer`. Each of the two buffers remembers what later frames changed
  while it was away, and repaints that too.
- **Scale:** widgets work in logical pixels; Standard is 1.0, **Large 1.25 (the default)**, Extra large 1.5
  ([ui-design.md](ui-design.md#accessibility-friendly-for-older-users-owner-2026-12-12)). A fullscreen window lowers
  the scale (never below 1.0) until 1280 logical pixels fit, the width the mockups need. Text, icons and hit targets
  scale together.
- **Interaction** (`interaction.c`, immediate mode): every widget records a hit region while it draws; pointer events
  are tested against the last frame's regions (at most 128, scanned from the top) and only a change of the hovered
  region redraws. A press and release on the same region activates it. Tab and Shift+Tab move the keyboard focus
  over focusable regions, Enter and Space activate the focused one, the focus ring shows only after keyboard use (like
  Windows). When a page puts the first focus (`first_focus`) on its chosen item, such as the chosen keyboard layout,
  that item takes Space but leaves Enter to the page's `key` handler (Next in setup) until Tab or a click moves the
  focus, as Enter on a chosen list item or radio button presses the default button in Windows. Typed text goes to a focused text field; other keys go to the application's `key` handler. The wheel moves
  the offset of the scrollable region under the pointer, and so does a press that moves 10 px up or down inside it (a
  finger on a touch screen): it scrolls and presses nothing. Keys repeat from a timerfd at the compositor's rate;
  events read in the same wake-up are dispatched first, so a release that came while a slow frame drew stops the repeat.
  Regions recorded while a clip is set are cut to it, so a row scrolled half out of a list takes clicks only where it
  shows; clips nest (`toolkit_clip_narrow` returns the clip `toolkit_clip_restore` puts back, for a card inside a
  scrolled page). A disabled region keeps its place in the order but is never hovered, pressed, focused or activated. Regions
  of one radio group (numbers 1 to 31 per frame) share the focus: Tab stops only at the checked member and the arrow
  keys move focus and choice to the neighbouring member. `toolkit_focus_reset` forgets focus, press and an open
  dropdown when an application shows a new page, and stops the key repeat: a held Enter never runs on through pages.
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
  `_filled`) are recoloured in the caller's colour; colour icons (`_color`) always keep their own colours. The compositor uses the same code for its pointer (`ic_fluent_cursor_24_filled` over
  `ic_fluent_cursor_24_regular`, 32 px).
- **Images** (`image.c`): raw premultiplied ARGB files made at build time (`tools/make_logo_image.py` writes the logo
  tile), scaled by pixman with a separable convolution when they shrink.
- **Widgets** (`widget.c`): buttons (standard and accent, each can be disabled) and text fields.
- <a id="window-chrome"></a>**Window chrome** (`chrome.c`): `toolkit_title_bar` draws the program's icon and title and
  the minimize, maximize and close buttons of Windows 11 (close turns red under the pointer); dragging the bar moves the
  window, a double click maximizes or restores it, and the window's 6 px edges and corners resize it.
- **Layer surfaces:** `toolkit_window_options_t.layer` makes the window a `zwlr_layer_surface_v1` instead of a toplevel
  (layer, anchors, size, exclusive zone, keyboard interactivity, namespace); `toolkit_window_set_layer_size` and
  `toolkit_window_set_keyboard` change it later (the taskbar grows over the screen for Start) and `toolkit_input_area`
  limits where the pointer reaches it.
- **Context menus** (`menu.c`): `toolkit_menu` draws an open menu over everything drawn before it (icon, label,
  shortcut, separators, disabled items, 44 px rows), flips it to stay on the screen, and returns the chosen item. The
  arrow keys move the focus without choosing (`TOOLKIT_REGION_MENU_ITEM`), Enter chooses, Esc and a click beside it
  close it. A right click, a long press, the Menu key or Shift+F10 give a region `TOOLKIT_SECONDARY`.
- **Graphs** (`draw.c`): `toolkit_draw_graph` draws a load over time as a thin line over a 22% filled area, from pixman
  triangles (Task Manager).
- **Settings that follow the system:** `toolkit_window_follow_accessibility` applies `/etc/ocarina/accessibility.conf`
  and watches it ([shell.md](shell.md#accessibility)).
- <a id="controls"></a>**Controls** (`choice.c`, `dropdown.c`), drawn with the tokens of `design/mockups.css` at the
  window's scale, each with hover, pressed, keyboard focus ring and disabled states:
  - `toolkit_toggle`: the "On"/"Off" text and a 40×20 switch (78 px together); click, Enter or Space flips it.
  - `toolkit_draw_radio`, `toolkit_draw_checkbox`: the marks alone (checked, disabled; a disabled ticked checkbox is the
    "always on" look) for cards and rows that take the click themselves.
  - `toolkit_checkbox`: a box with a label; the whole area takes clicks.
  - `toolkit_card`: a selectable card or row that draws its background, border and focus ring and returns its state;
    the caller draws the content. `TOOLKIT_CARD_CHOICE` (one of several, accent gradient and 2 px accent border, in a
    radio group for the arrow keys), `TOOLKIT_CARD_TICK` (on or off, soft accent fill) and `TOOLKIT_CARD_ROW` (list row,
    accent tint and marker); `TOOLKIT_CARD_QUIET` and `TOOLKIT_CARD_DISABLED` draw a dashed border.
  - `toolkit_segmented`: equal segments with optional icons, one chosen (the mockup's `.segmented`), a radio group.
  - `toolkit_dropdown`: the closed control shows the choice; activating it opens a list of options (label and an
    optional detail line, 44 px rows, at most 8 visible, then the wheel and the keys scroll). The compositor has no
    popup surfaces yet, so the list is drawn inside the window after the application's frame: it lies on top, a
    transparent region under it closes it on an outside click, and while it is open it takes every key (arrows, Home,
    End, Enter or Space choose, Escape or Tab close). Options and the choice must outlive the frame.
  - `toolkit_draw_progress`: a rounded bar with the purple-to-accent gradient.
  - `toolkit_slider`: a track, the filled part and a thumb; drag, click on the track, or Left and Right in steps.
- **Vector images:** `toolkit_vector_open` parses an SVG once (nanosvg) and `toolkit_vector_draw` renders it into an
  image with a paint callback per shape id, so a page recolours parts of a drawing (the Time zone page's map) without
  parsing it again.
- **Event sources:** `toolkit_window_add_source` adds a file descriptor to the loop's `poll` with a callback (the setup
  wizard follows the installer's pipe this way) that returns 1 when the window must redraw, so an event that changes
  nothing (a PID file in a watched folder, another adapter's address) costs no frame; `toolkit_redraw_after` asks for one frame after a delay (a clock).
- <a id="high-contrast"></a>**High contrast:** `toolkit_window_set_high_contrast` draws like the Windows "Aquatic"
  theme: a black background, see-through tints and overlays left out, solid surfaces dark grey, text white, the accent
  and links light cyan, strokes at least 2 px.
- <a id="read-aloud"></a>**Read aloud:** every focusable region can carry a name (`toolkit_next(canvas,
  &(toolkit_next_t){ .name = name, .role = TOOLKIT_ROLE_LIST_ITEM })` before the widget); with `read_focus` on, the region
  the keyboard moves to is read as name, role and state in Windows Narrator's words ("Wi-Fi, toggle switch, on", "Next,
  button", "English, radio button, selected"): widgets set their own role and state, a checked region adds "selected".
  `toolkit_speak` reads any text
  ([voice.md](voice.md)).

## Compositor
- Socket `$XDG_RUNTIME_DIR/wayland-0`; globals `wl_compositor`, `wl_subcompositor`, `wl_shm` (ARGB8888, XRGB8888),
  `wl_output`, `wl_seat` (pointer, keyboard with an xkb keymap in a memfd), `xdg_wm_base`, `zwlr_layer_shell_v1` 4 and
  `zwlr_foreign_toplevel_manager_v1` 3 (protocol files vendored in `third_party/wlr-protocols/`); `zwp_linux_dmabuf_v1`
  for Mesa clients comes next.
- <a id="layer-shell"></a>Layer shell (`layer_shell/`): surfaces on the background, bottom, top and overlay layers,
  placed by their anchors, size and margins. Exclusive surfaces go first, top layer down, each taking its zone off the
  usable area; maximized and snapped windows follow that area when it changes. A surface that asks for the keyboard
  exclusively gets every key while it is mapped; an on-demand one gets the keyboard only when clicked, so mapping it
  never takes the keyboard from a window. A tap of the Windows
  key alone goes to the surface with the namespace `taskbar`, which opens Start.
- <a id="stacking"></a>Stacking (`scene.c`): background and bottom layers, then the windows (the one used last on top),
  then the top and overlay layers. A fullscreen window on top covers the taskbar too, like a game on Windows, until Start
  or a taskbar menu (a surface that takes the keyboard exclusively) opens over it.
- <a id="window-management"></a>Windows (`xdg_shell/`): toplevels with titles, app ids, interactive move and resize.
  A new window opens in the middle of the usable area, each one a step lower and to the right, always fully inside it.
  Dragging a window to the left or right screen edge snaps it to that half, to the top edge maximizes it; a tinted box
  shows where it will land. Dragging a maximized or snapped window by its title bar gives back its old size under the
  pointer. Win+Left and Win+Right snap (and come back from the other half), Win+Up maximizes, Win+Down restores and then
  minimizes, Alt+F4 asks the focused window to close. A tap of the Windows key alone and Win+S go to the taskbar (as the
  key itself and as the Search key): Start and search open there.
- <a id="taskbar-protocols"></a>Window list (`foreign_toplevel/`): every toplevel's title, app id and state
  (activated, minimized, maximized) goes to the taskbar, which can activate, minimize and close windows with it.
- <a id="alt-tab"></a>Alt+Tab (`window_switcher/`): while Alt is held, a panel in the middle of the screen shows a
  thumbnail of every window (minimized ones too), the one used last first; Tab and Shift+Tab move the choice, letting
  go of Alt activates it, Esc cancels.
- <a id="output"></a>Output (`output/`): one renderer, two backends.
  - `output/output.c` asks the backend for the image the frame goes into (`frame_begin`, which may grow the damage by
    what that image missed), composes the frame there, clipped to the damage, and hands the damage to the backend.
    While a frame is on its way (`presenting`), new damage waits; the backend calls `output_presented`, which sends the
    frame callbacks and repaints what came in meanwhile. So the screen changes at most once per refresh and only where
    something changed; an idle desktop presents nothing. When the backend cannot show anything (no display, no DRM
    master) the damage and the frame callbacks wait, so clients pause instead of drawing unseen frames. SIGUSR1 logs
    `[wayland] frames presented: N at second S` (S is the second of the minute, for the idle check of step 29).
  - `output/kms/`: KMS on a `/dev/dri/cardN`, the way wlroots and Weston drive DRM. The card is chosen by its
    connectors, not its number (`kms_card.c`): every card in `/dev/dri` is probed, and the one with a connected display
    wins, a built-in panel (eDP, LVDS, DSI, like Mutter's `meta_output_is_laptop_panel`) before an external one, then
    the lowest number. So on a laptop with an integrated and a discrete GPU the card wired to the panel or the HDMI port
    drives the screen, whichever number it got. The log names it: `[wayland] KMS: /dev/dri/card1 (amdgpu) drives the
    screen: eDP-1 connected`. It takes DRM master, picks the connected connector (the built-in panel first), its preferred mode, a CRTC its encoder can drive and (atomic) that CRTC's primary and cursor
    planes, found by their `type` property, with property ids looked up by name (`kms_probe.c`). Frames are drawn
    straight into XRGB8888 dumb buffers (`kms_buffer.c`, `kms_frame.c`), with no shadow image, the way wlroots' and
    Weston's pixman renderers do it. Each buffer keeps the damage it missed (buffer age), so a frame redraws only the
    new damage plus what changed while that buffer was not drawn. While frames are sparse (an idle desktop, typing,
    the clock) there is one buffer: the frame is drawn into the buffer on the screen and `MODE_DIRTYFB` pushes the
    damaged rectangles out (virtio-gpu copies them to the host then; a driver that answers `ENOSYS` scans the buffer
    out as it is). A frame within 33 ms of the last one (motion: a drag, an animation, a game) creates a second buffer,
    a copy of the screen, and from then on frames go into the buffer that is not shown and a nonblocking atomic commit
    with `PAGE_FLIP_EVENT` flips to it; one second without frames gives the second buffer back. So the KMS desktop
    holds one screen-sized buffer when idle, like the fbdev shadow image. The first frame carries the modeset
    (`ALLOW_MODESET`, a `MODE_ID` blob). Without `DRM_CLIENT_CAP_ATOMIC` it uses `SETCRTC` for the modeset and
    `MODE_PAGE_FLIP` for flips (`kms_commit.c`). The flip event is read from the DRM fd in the event loop: no polling.
    A driver that refuses the cursor plane gets the pointer drawn into the frame; one that refuses the atomic modeset
    gets legacy `SETCRTC` and page flips from then on.
  - The pointer is a hardware cursor when the driver has one: two ARGB8888 buffers of `DRM_CAP_CURSOR_WIDTH` ×
    `HEIGHT` used by turns (a new framebuffer makes virtio-gpu upload the image), placed through the cursor plane with
    `HOTSPOT_X/Y` (after `DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT`), or `MODE_CURSOR2` on legacy drivers. A pointer move is
    then a cursor-only commit and repaints nothing; one commit is in flight at a time, so moves wait for the last flip
    and merge. A client cursor larger than the plane is drawn into the frame instead.
  - Hot-plug (`kms_hotplug.c`): a `NETLINK_KOBJECT_UEVENT` socket; a `SUBSYSTEM=drm` uevent with `HOTPLUG=1`
    reprobes the connectors. Another mode gets a new buffer, the new size goes to every `wl_output`, the layers are
    arranged again and fullscreen windows reconfigured; no connected display stops presenting until one comes back.
  - DRM master: taken once at start. Init starts the compositor only after the boot's `drm_test` has exited
    (`after=drm_test`, `ready=exit` in [init.md](../kernel/init.md)), so the card is free; if `SET_MASTER` still fails,
    the log says `[wayland] KMS: cannot become DRM master of /dev/dri/cardN: <error>` and the compositor uses
    `/dev/fb0`. Our kernel never takes master from an open file; a driver that does (Linux under logind) refuses a
    commit or `DIRTYFB` with `EACCES`, and then frames wait. `SET_MASTER` is tried again only on an event: the next
    frame that has something to show, or a DRM uevent; with master back the next frame sets the mode and redraws the
    whole screen. No timer.
  - `output/framebuffer/`: `/dev/fb0` through the fbdev ioctls. Frames are drawn into a shadow image (the fbdev memory
    is often video memory, slow to read) and the damage is copied out at once; the frame counts as shown one refresh
    (16 ms) later.
  - The choice at start: KMS when a card has a connected connector, except on the firmware's display-only scanout
    (`simpledrm`) while `/dev/fb0` works, which shows the same pixels without dumb buffers and full-frame copies; then `/dev/fb0`; then KMS on the firmware scanout. A native driver that takes the display and releases
    `/dev/fb0` therefore gets KMS. The log says which: `[wayland] output 1280x800 on /dev/dri/card0 (KMS)` (the chosen card) or
    `on /dev/fb0`, and `[wayland] KMS: atomic commits, hardware cursor plane`.
- Input: every keyboard and pointer in `/dev/input/` (`EVIOCGBIT`: relative or absolute axes, or the key `KEY_A`),
  handled by event type (relative and absolute motion, buttons, wheel, keys), so mice and tablets need no sorting;
  libinput later. The ACPI power button and the lid switch stay unopened: the kernel powers off on the power button
  when no program reads it ([drivers/platform.md](../drivers/platform.md)).
- Touch screens: an absolute device's `BTN_TOUCH` is the left button, so a tap clicks and a drag scrolls in toolkit
  windows; multi-touch gestures and `wl_touch` come with the shell.
- <a id="keyboard-layouts"></a>Keyboard layouts: `distribution/desktop/keyboard_layouts.table` (`name|title|letters`,
  name `layout` or `layout-variant`) is the one list; `tools/compile_keymap.c` (host, libxkbcommon) writes the full
  keymap of every row at build time (`/usr/share/ocarina/keymaps/<name>.xkb.gz`, about 10 KiB each, gzip-compressed), so the
  image carries no xkb data directory. They ship with the table (`/usr/share/ocarina/keyboard-layouts.table`, read by
  the setup wizard) as the `archive:keymaps` boot module. The compositor reads `/etc/ocarina/keyboard.conf`
  (`layout=hu,us`, `variant=,intl`: comma lists like Debian's `/etc/default/keyboard`; `us` without the file), watches
  it with inotify (a change applies at once) and switches to the next layout on Win+Space. Clients get the active
  keymap in a sealed memfd, again after every switch.
- It draws the pointer itself; the kernel draws nothing on the screen once the splash is gone.
- Idle means no work: one `epoll` loop, redraw only damaged regions on a client commit or an input event, frame
  callbacks only after a flip (or one refresh after an fbdev copy).
- `display=yes` service, so it starts after the boot splash has left the screen ([init.md](../kernel/init.md#boot-splash)).

## Build
`distribution/wayland.mk` builds everything with the host `gcc` into `build/wayland/`: the xdg-shell glue from
`wayland-scanner`, `ocarina-compositor`, `libocarina-toolkit.so.0`, `ocarina-setup`, the shell programs
(`ocarina-taskbar`, `ocarina-desktop`, `ocarina-files`, `ocarina-settings`, `ocarina-task-manager`, [shell.md](shell.md)),
their desktop entries as the `archive:applications` module, `wayland_test`, the keymaps
archive from `tools/compile_keymap.c`, the icon pack and the logo image. HarfBuzz 15.2.0 and Inter 4.1 are release downloads,
checked by sha256 and unpacked into the ignored `third_party/harfbuzz/` and `third_party/inter/` by
`tools/fetch_release.sh` (cached in `~/.cache/ocarina-os/releases`). The build host needs `libwayland-dev`,
`wayland-protocols`, `libpixman-1-dev`, `libxkbcommon-dev` and `libfreetype-dev` (Ubuntu 24.04 packages) and `g++`.
The release ISO carries `/usr/bin/ocarina-compositor` (it tells init it is ready once its socket listens, `ready=notify` in
[init.md](../kernel/init.md)), `/usr/bin/ocarina-setup` (the `setup` service, `after=compositor`), the toolkit and its libraries as `lib:` boot modules, the font,
the keymaps, the icon pack, the logo, and the licence texts of the icons, the font and HarfBuzz in
`/usr/share/licenses/` (files on the ISO, not modules). `make iso-wayland-test` adds the test client as a service
(`ocarina-wayland-test.iso`) and leaves out the `drm_test` service (the compositor would wait for it to exit, and step 3
runs it already); `make test` step 29 boots it ([testing.md](../testing.md)). The KMS backend uses the Linux DRM UAPI
headers (`<drm/drm.h>`, `<drm/drm_mode.h>`) of the build host directly, not libdrm.

## Status
Compositor: `distribution/desktop/wayland_compositor/` (`main.c`, `surface.c`, `scene.c`, `seat.c`, and `output/`
(with `kms/` and `framebuffer/`), `xdg_shell/`, `layer_shell/`, `foreign_toplevel/`, `window_switcher/`,
`keyboard_layout/`; `wl_compositor` 5,
`wl_shm`, `wl_output` 4, `wl_seat` 7, `xdg_wm_base` 2 with toplevels, fullscreen, move, resize, maximize, minimize and
snapping; popups are dismissed at once). `distribution/userspace/wayland_test/` is the boot check: an upstream
libwayland-client window that must get a configure, a frame callback, keyboard focus and the keymap; then it finds the
compositor through `SO_PEERCRED` and sends it SIGUSR1 once a second, 30 times. `make test` step 29 runs it on
`/dev/fb0` (standard VGA) and on KMS (virtio-gpu, with a QMP screendump); in the reports it takes the first second in
which start-up has settled (the shell's taskbar and desktop layers mapped, no frame since the report before) and
requires no frame in the 3 seconds after it, skipping a window that holds the taskbar clock's minute tick
([testing.md](../testing.md)).

Setup wizard ([setup-wizard.md](setup-wizard.md)): all 14 pages, every answer saved and applied, the install through
`ocarina-install`; `make test` step 2 checks the first page change and step 38 walks every page, installs and boots the
result ([backlog.md](../backlog.md), UI-1).

The kernel has `signalfd` (libwayland's `wl_event_loop_add_signal`) and memfd seals, which the keymap memfd uses
([linux-abi.md](../kernel/linux-abi.md#signalfd)).

## Order of work
1. Compositor skeleton: globals above, shm windows, xdg-shell toplevels, pointer and keyboard; a boot check that an
   upstream Wayland client (`weston-simple-shm` or our test client) shows a window.
2. ✅ 2026-12-17: toolkit: window, input and focus, shapes, gradients, wallpaper, text (Inter), icons, images, buttons,
   text fields, keycaps; ✅ 2026-12-18: toggles, radio and checkbox marks, checkboxes, selectable cards and rows,
   segmented controls, dropdowns, progress bars, radio groups on the arrow keys.
3. ✅ 2026-12-19: setup pages 1–14 with real actions (language, text size and voice, keyboard, time zone, date, network,
   disk and install through `ocarina-install`, account, privacy, apps, summary). Every state, click, key and touch works
   (what is left: [setup-wizard.md](setup-wizard.md#not-done-yet)).
4. ✅ 2026-12-17: the old compositor, setup, terminal, `proto.h`, `kernel/wayland/` and the kernel cursor are deleted;
   `make test` steps 2, 3, 23 and 27 check the new compositor.
5. ✅ 2026-12-19: shell like `design/desktop-mockup.png`: desktop icons, taskbar, Start menu, File Explorer, Settings,
   Task Manager, snapping, Alt+Tab ([shell.md](shell.md)); the terminal and notifications are next.
