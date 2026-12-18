# Ocarina UI design system

A Windows 11-style layout (centered taskbar, Start menu, rounded windows, translucent surfaces) with our **own** visual
identity. We don't copy Microsoft brand assets: no Windows logo, no Segoe UI font, no Windows wallpapers and no icons taken from Windows itself.
We use openly licensed fonts and icons instead (the MIT-licensed Fluent UI System Icons are allowed: they are an open-source release, not Windows brand assets).
Third-party apps' own icons are fine where they stand for that app (an installed app's icon from its package, the app list in the setup wizard):
they are not part of our icon set and never decorate anything else.

**The UI must look like these mockups** (layout, colours, spacing, icon style): [desktop](../design/desktop-mockup.png) · [Start menu + quick settings](../design/start-menu-mockup.png).
Screens drawn at the default "Large" text size (125%): [Task Manager processes](../design/task-manager-mockup.png) · [Task Manager performance](../design/task-manager-performance-mockup.png) ·
[Settings → Taskbar](../design/settings-taskbar-mockup.png) · [left-aligned taskbar + Start](../design/desktop-left-taskbar-mockup.png) · [Settings → Accessibility](../design/settings-accessibility-mockup.png) ·
[Settings → Display](../design/settings-display-mockup.png) · [Settings → Installed apps](../design/settings-apps-mockup.png) · [Settings → Privacy & permissions](../design/settings-privacy-mockup.png) · [Privacy → Camera](../design/settings-privacy-camera-mockup.png) · [Privacy → one app (Chrome)](../design/settings-privacy-app-mockup.png) · [search flyout](../design/search-flyout-mockup.png) ·
[desktop context menu](../design/desktop-context-menu-mockup.png) · [file context menu in File Explorer](../design/file-context-menu-mockup.png) · the [setup wizard](#setup-wizard-owner-2026-12-12-redesign-from-scratch) pages.

Sources live in [design/](../design): [mockups.css](../design/mockups.css) holds the design tokens and components (the only copy),
[shell.js](../design/shell.js) builds the wallpaper, desktop icons, taskbar, Start menu and File Explorer the screens share, and each HTML file
picks a view with a hash route:

| File | Routes → PNG |
|------|--------------|
| `desktop-mockup.html` (Standard size) | `#desktop` → `desktop-mockup.png`, `#start` → `start-menu-mockup.png` |
| `desktop-large-mockup.html` | `#left-start` → `desktop-left-taskbar-mockup.png`, `#search` → `search-flyout-mockup.png`, `#desktop-menu` → `desktop-context-menu-mockup.png`, `#file-menu` → `file-context-menu-mockup.png` |
| `task-manager-mockup.html` | `#processes` → `task-manager-mockup.png`, `#performance` → `task-manager-performance-mockup.png` |
| `settings-mockup.html` | `#taskbar`, `#accessibility`, `#display`, `#apps`, `#privacy`, `#privacy-camera` → `settings-<route>-mockup.png`, `#privacy-app-chrome` → `settings-privacy-app-mockup.png` |
| `setup-mockup.html` | `#welcome`, `#accessibility`, `#keyboard`, `#timezone`, `#datetime`, `#network`, `#edition`, `#disk`, `#disk-erase`, `#disk-manual`, `#disk-format`, `#account`, `#privacy`, `#apps`, `#summary`, `#progress`, `#done` → `setup-<route>-mockup.png` (the `disk-*` routes are states of the Disk step); the map is `world-timezones.svg` (open it with `#cet` to select Central European Time) |

Render with headless Chrome at `--window-size=1920,1080` and `--virtual-time-budget=4000` (so Inter loads), with a profile
in `.tmp/`. Large screens put `class="text-size-large"` on `<html>`: CSS `zoom: 1.25` on a 1536×864 logical page, which is
exactly what the OS does at 125%.
The toolkit is written in Rust (`tiny-skia` for 2D drawing, `fontdue` for glyph rasterizing).

## Logo
Official OcarinaOs logo: [design/ocarina-logo-source.png](../design/ocarina-logo-source.png). It shows a glowing blue-purple
ocarina on a rounded dark tile, 1672x941 with a dark background. It is used for the Start button on the taskbar, the boot
splash (done: `distribution/desktop/splash/`, [boot.md](../kernel/boot.md#boot-splash)) and the setup wizard. In phase U1, crop it to the square tile and export the sizes the shell needs
(16, 20, 24, 32, 48, 256 px, RGBA). The source stays here.

## Assets (open licenses)
| Asset | Choice | License |
|-------|--------|---------|
| UI font | Inter (body), Inter Display (titles) | SIL OFL |
| Monospace font | JetBrains Mono | SIL OFL |
| Icons | Ready-made sets only, never drawn by us (owner, 2026-12-12: CC0 or MIT). [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons) (MIT), as in the mockups: `_color` icons for apps, files, folders, desktop items and notifications; `_regular` / `_filled` glyphs for toolbars, navigation, tray, caption buttons, chevrons, quick settings and Task Manager, recoloured to the text colour (`#212121` in the files; the mockups invert them to white). In the mockups and in our shipped icon set, third-party apps get a fitting Fluent icon, never their brand logo; the running system shows each app's own icon from its package (see the apps step of the setup wizard). Other CC0 sets only where Fluent has no icon: today just the plain colour folder from [cc0-fluent-icons](https://github.com/luisrguerra/cc0-fluent-icons). Ship the MIT licence text with the icons; list every icon file with its source in a `SOURCES.md` next to it ([design/icons/SOURCES.md](../design/icons/SOURCES.md)) | MIT / CC0 |
| Wallpapers | our own, generated/drawn for OcarinaOs | ours |
| Text-to-speech voice | [Piper](https://github.com/OHF-Voice/piper1-gpl), medium Hungarian voices `hu_HU-imre-medium` (no attribution), `hu_HU-anna-medium` and `hu_HU-berta-medium` (credit Hi-Fi TTS, CC BY 4.0), all on Piper's commercial-use list; bundle only the retrained copies (MODEL_CARD names rdh or hifi_tts_92, not lessac) and ship each MODEL_CARD | GPL-3.0 engine (a separate userspace program; ship its source), voices CC0 / CC BY 4.0 |

## Design tokens (dark theme default, light theme supported)
| Token | Dark | Light |
|-------|------|-------|
| `background_desktop` | wallpaper | wallpaper |
| `surface_mica` (window background) | `#202020` at 85% opacity + blurred wallpaper | `#F3F3F3` at 85% opacity + blur |
| `surface_acrylic` (taskbar, Start, flyouts) | `#2C2C2C` at 70% opacity + strong blur | `#FAFAFA` at 70% opacity + strong blur |
| `surface_card` | `#FFFFFF` at 5% opacity | `#FFFFFF` at 70% opacity |
| `stroke_subtle` | `#FFFFFF` at 8% opacity | `#000000` at 6% opacity |
| `text_primary` / `text_secondary` | `#FFFFFF` / `#C5C5C5` | `#1A1A1A` / `#5C5C5C` |
| `accent` (user-selectable) | `#4CC2FF` | `#0067C0` |

Geometry: window corner radius 8 px, control radius 4 px, flyout radius 8 px, spacing grid 4 px.
Typography (Inter): caption 12, body 14, body-strong 14 semibold, subtitle 20 semibold, title 28 semibold (sizes at the "Standard" text size; see Accessibility).
Motion: 150–250 ms ease-out. Windows open with scale 0.95 → 1 plus fade. Respect a "reduce motion" setting.
Shadows: windows get a 2-layer soft shadow. The active window has a stronger shadow than inactive ones.

## Shell components
| Component | Behaviour |
|-----------|-----------|
| Taskbar | 48 px high, acrylic, 44×44 buttons. Start, search, pinned and running apps centered. Running indicator is a pill under the icon, optional count badge on the icon. System tray right: keyboard layout, network, volume, battery, clock/date, notifications. Settings → Personalization → Taskbar (live preview at the top): **alignment Left / Center**, search **box / icon only / hidden**, size **Standard / Large / Extra large** (follows the text size), auto-hide, which pinned apps and tray icons show, badges, show on all displays |
| Left alignment | Start, search, task view and apps start at the left edge (Windows 11 behaviour). The Start menu then opens from the bottom-left corner instead of the centre; the tray stays right |
| Search flyout | Opens above the taskbar search box: query field, filter chips (All, Apps, Documents, Settings, Folders, Web), top result with a preview pane and actions (Open, pin, file location, app permissions, uninstall), then apps, files, settings and web results. Results show the Runs as pill |
| Start menu | Search box, pinned app grid (6 columns), "Recommended" recent files, user avatar + power button |
| File Explorer | Tabs, address bar with breadcrumbs, navigation pane (Home, Desktop, Documents, Downloads, drives, **Network**), icon/details views, right-click context menu. Network lists the PCs and shared folders on the local network; a folder's context menu has "Share on the network" (DESK-3) |
| Recycle Bin (owner, 2026-12-12) | On the desktop and **pinned to the taskbar** by default. The icon is **full whenever at least one item is in the bin** and empty otherwise (Fluent `bin_recycle_full` / `bin_recycle`), updated live. Delete moves to the bin, Shift+Delete deletes for good after a confirmation; the bin window offers Restore, Restore all and Empty Recycle Bin (DESK-1) |
| Window chrome | Title bar with app icon + title, minimize/maximize/close (close turns red on hover). Snap layouts on hovering maximize. Drag to an edge to snap |
| Quick settings | Wi-Fi, Bluetooth, airplane mode, do not disturb, night light, app permissions; brightness + volume sliders; network status line |
| Notifications | Toasts bottom-right, notification center with calendar |
| Privacy alerts (owner, 2026-12-13) | **Consent first:** an app gets a protected resource only after the user said yes. If the app's answer is still *Ask*, its request **waits** (it does not fail) while the permission prompt asks the user: Allow once / Always allow / Don't allow. If the answer is *Never*, or an app tries a way around the prompt (raw device access, reading another app's window), it is blocked and a toast says, in plain words, which app tried what ("Game Shield tried to take a screenshot. It was blocked."), with **Allow once**, **Always allow**, **Keep blocking** and **Details**, so the user can still allow it from the toast; repeated attempts are grouped into one toast. Suspected data theft (reading browser passwords or cookies, wallets, mass reading of personal files followed by an upload) gets a red alert and the app is paused until the user decides. While a camera, microphone, screen recording or location is in use, a coloured dot sits in the system tray with the app's name on hover. Every alert is listed in Privacy & permissions → Recent activity. **Business edition (owner, 2026-12-13):** the organisation's administrator sets the permissions centrally (per app, per role); a locked answer shows a lock and "Managed by your organisation", the user cannot change it, the prompt and the toast offer no Allow button for it (only Details and "Ask your administrator"), and blocked attempts also reach the administrator's audit log (ENT-4) |
| Settings | Left navigation (user card, search, Home, System, Bluetooth & devices, Network & internet, Personalization, Apps, Accounts, Time & language, Gaming, Accessibility, Privacy & permissions, Update), breadcrumb title and cards on the right, two card columns when the page is wide. Pages drawn so far: **Taskbar**; **Accessibility** (text and icon size with preview, read aloud with hotkey, Hungarian voices Anna / Berta / Imre and English voices, speed, read selected text, test voice; high contrast, reduce motion, keep notifications, keyboard hints, magnifier); **Display** (monitor tiles at relative size dragged into place with a snap guide on the shared edge, Identify, Extend / Duplicate / Show only on N dropdown, expanded Multiple displays options, scale, resolution, refresh rate, orientation, brightness, night light, HDR); **System → Storage → Advanced → Virtual memory** (planned, MEM-7: one 44 px row per internal drive with No swap / System managed / Custom size, initial and maximum MiB, priority; a zram row with its size; current swap usage; locked for non-administrators; see [memory.md](../kernel/memory.md)); **Apps → Installed apps** (search, filter All / Windows / Linux / Native, sort, list with publisher, date, size, Runs as pill and a `…` menu with Modify / Uninstall; Default apps and Startup under Apps); **Privacy & permissions** (one table of every app × camera, microphone, files, screen recording, location, network; the latest blocked app with a Recent activity button; malware protection). **Per app, like macOS (owner, 2026-12-13):** the setup choice is only the default for apps that have not asked yet; every app gets its own answer. Each answer is **Allow / Ask / Never**, drawn as a 44 px chip with a glyph and the word (green check, grey question mark, red prohibited sign), so it never relies on colour alone; — means the app never asked. The table's first row, dashed, is *Default for new apps*. Column headers and app rows are buttons with a chevron. Clicking a permission column opens its page (e.g. *Camera*: the default for new apps — Ask every time / Always allow / Never — and the list of every app that asked, each with its icon, Runs as pill, "Last used 2 min ago" or a green **In use now** camera badge, and its own Allow / Ask / Never picker). Clicking an app opens its page (icon, name, Runs as pill, publisher and version; every permission with its picker and last use; a Recent use list; "Reset all permissions" so the app asks again). The prompt itself offers **Allow once** (the default button; the app stays at Ask), **Always allow** (saved as Allow) and **Don't allow** (saved as Never), says "Your answer counts for this app only", and the answer lands on these pages |
| Task Manager | Navigation: Processes, Performance, Startup apps, Users, Services, Settings. Processes: search in the title bar, Run new task / End task / Efficiency mode, columns Name, Runs as (Linux / Windows / Native pill), CPU, Memory, Disk, Network, GPU with totals and a heat tint, groups Apps and Background processes. Performance: device list with live graphs (CPU, memory, each disk, network, GPU) and per-core CPU graphs |
| Context menus (owner, 2026-12-12) | Right-click on the **desktop background**: View ›, Sort by ›, Refresh, Next desktop background, New › (folder, text document, shortcut), Display settings, Personalize, then entries added by installed apps (e.g. "Open in Terminal", a GPU vendor panel), then "Show more options". Right-click on a **file or folder**: a row of icon buttons at the bottom (Cut, Copy, Rename, Share, Delete) plus Open, Open with ›, Compress to ›, Copy as path (Ctrl+Shift+C), Properties (Alt+Enter), app entries ("Edit with …", "Open with …"), "Show more options" for the full classic list. Acrylic surface, 8 px radius, 44 px rows, 16 px Fluent icons (24 px at Large), keyboard shortcuts right-aligned, submenus open on hover and on the right arrow key. Apps register entries through freedesktop `.desktop` actions / Wine's registry shell verbs, so Windows apps installed through the Game Layer appear too |
| Display arrangement (owner, 2026-12-12) | Settings → Display shows each monitor as a tile at its relative physical size; the user **drags tiles** to match the desk layout and tiles snap edge to edge (no gaps, no overlap). The arrangement defines the compositor's global coordinate space: the pointer and windows cross only along shared edges, at the matching position, so moving the mouse right off monitor 1 enters monitor 2 at the same height. Options: Identify (big number on each screen), Detect, Make this my main display (taskbar, notifications), Duplicate / Extend / Show only on N, **Ease cursor movement between displays** (scales the crossing point when monitors differ in height or DPI so the pointer never gets stuck on a corner), Remember window locations per monitor set, Minimize windows when a monitor is disconnected. Stored per set of connected monitors (EDID serials) and restored on hotplug (GFX-4) |

## Rendering rules
- Every surface is drawn by the compositor or by client apps in userspace. Nothing is drawn in the kernel.
- Blur is computed once per wallpaper change for static backgrounds (cached), not every frame. This keeps idle CPU near 0.
- Text uses anti-aliased glyph atlases (grayscale AA, gamma-correct), cached per size.
- Scale with the display: 100/125/150/200% scaling. Lay everything out in logical pixels.
- **Cursor and dragging never leave trails (owner, 2026-12-14):** the pointer is a KMS cursor plane (GFX-2), so it moves without redrawing anything. A dragged window is moved by the compositor and composited in one page flip per vblank, and the damage of both the old and new rectangles is repainted. A UI test drags a window and a desktop icon across the screen and checks that no pixels of the old position remain.
- **Several monitors (GFX-4):** each output has its own scale and refresh rate, the cursor and windows cross between them without trails, and Settings → Display arranges them.

## Interaction completeness (owner, 2026-12-13)
No shell part is done until every input on it works. Each component's doc row or ticket carries an interaction table, and review checks it:
- **States:** default, hover, pressed, focused (visible focus ring), selected, disabled, each drawn as in the mockups.
- **Mouse:** left click, double click where Windows has one, right click (the component's context menu, or deliberately nothing), middle click where it makes sense (close a tab or taskbar window), drag and drop, scroll wheel, tooltips on hover after 500 ms.
- **Keyboard:** Tab and Shift+Tab order, arrow keys inside lists and menus, Enter and Space activate, Esc closes, the Menu key and Shift+F10 open the context menu, the Windows-style shortcuts listed in the menus.
- **Touch and pen:** tap, long press = right click, swipe where Windows has one.
- **Menus:** every entry shown does its job. No placeholder or dead entries; an entry that cannot work yet is not shown.
- **Tests:** a UI test injects input through evdev/QMP for each row of the table and compares screenshots with the mockups in `docs/design/`.

## Accessibility: friendly for older users (owner, 2026-12-12)
- **Bigger by default:** the setup wizard asks for the text and icon size: Standard, Large (default, 125%) or Extra large
  (150%). The setting scales fonts, icons, the taskbar height and hit targets together. Minimum hit target 44×44 logical px:
  context menu rows, Settings and File Explorer navigation rows, window title bars (caption buttons) and the Allow / Ask / Never pickers and chips are 44 px high, taskbar buttons 44×44 (owner, 2026-12-12: not the 40 px Windows uses); the taskbar search box and tray are hit-tested over the full
  taskbar height.
- Icon sizes at Large: taskbar 32 px, desktop 64 px, Start menu grid 48 px, Explorer list 24 px.
- **Read aloud:** every control exposes its role, name and state in an accessibility tree. A screen reader service reads
  the focused control and selected text through Piper (hotkey, plus "Read aloud" in context menus). Prefer the AT-SPI
  protocol so Orca and GTK/Qt apps work unchanged.
- High-contrast theme, contrast of at least 4.5:1 for all text, keyboard access to everything, no information by colour alone.
- Respect "reduce motion" and keep notifications on screen until dismissed when the setting asks for it.

## Setup wizard (owner, 2026-12-12: redesign from scratch)
The old wizard was unusable and was deleted on 2026-12-17. The new one (`distribution/desktop/setup_wizard/`, a Wayland client
on the toolkit, [compositor.md](compositor.md), page contract in [setup-wizard.md](setup-wizard.md)) is built from the mockups
below. Page 1 (welcome and language) and page 7 (personal or work use) are done; the other pages are ticket UI-1 in
[backlog.md](../backlog.md).
Mockups (Large text): [welcome and language](../design/setup-welcome-mockup.png) · [text size and voice](../design/setup-accessibility-mockup.png) ·
[keyboard](../design/setup-keyboard-mockup.png) · [**time zone**](../design/setup-timezone-mockup.png) · [date and time](../design/setup-datetime-mockup.png) ·
[network](../design/setup-network-mockup.png) · [personal or work use](../design/setup-edition-mockup.png) · **disk**: [beside Windows (default)](../design/setup-disk-mockup.png),
[erase chosen](../design/setup-disk-erase-mockup.png), [manual partitioning](../design/setup-disk-manual-mockup.png), [format dialog](../design/setup-disk-format-mockup.png) ·
[account](../design/setup-account-mockup.png) · [privacy defaults](../design/setup-privacy-mockup.png) · [apps](../design/setup-apps-mockup.png) · [**summary**](../design/setup-summary-mockup.png) ·
[progress](../design/setup-progress-mockup.png) · [done](../design/setup-done-mockup.png).
- **Shape:** one full-screen window over the wallpaper, a step list on the left (done steps ticked), one question per
  page, Back / Next at the bottom right, Large text by default, and every page readable aloud. The welcome page has a big
  "Read this page aloud" card and can be answered by voice-guided keyboard alone. Every later page has an **icon-only read-aloud
  button** (Fluent `read_aloud`, a 48 px round button, accessible name "Read aloud") at the top right, in the footer on
  Progress and Done, with its shortcut shown beside it as keycaps (Ctrl+Alt+R).
- **Steps:** Language → Text size and read aloud → Keyboard layout (with a test field) → **Region and time zone** →
  Date and time → Network (Wi-Fi list, skip allowed) → **Personal or work use** → Disk (INST-1: pick the target disk, then install beside another OS (default when one is found) / use free space /
  erase this disk / manual partitioning) → Account (name, password, picture) → Privacy
  defaults (U7 permissions) → Apps to install (Chrome, Steam, media player, office) → Summary → Progress → Done.
- **Personal or work use page:** two large cards, "For personal use" (free, the default: one administrator account,
  no roles) and "For work or organisation" (Business edition, roadmap U9: roles, admin-only installs, directory join,
  disk encryption on by default). Choosing work asks for the organisation's licence or a directory server; the choice
  can be changed later in Settings → System → Edition without reinstalling.
- **Disk page (owner, 2026-12-13: never erase other systems by default, dual boot is common):**
  - **Pick the target disk first:** every disk is a card with model, size, bus (NVMe / SATA / USB) and what is on it
    ("Windows 11 · 410 GB used", "Data, NTFS · “Games”", "Ubuntu 24.04", "Empty"), detected from partitions and OS boot files. Disks
    the user did not pick are **never touched**, and a calm line under the cards says so ("Your other disks will not be changed.");
    the USB stick the installer runs from is a greyed, dashed card without a radio ("Setup is running from it").
  - **Then how to install on it:** a row of three method cards under "How should OcarinaOs use the <disk>?", with the
    chosen method's details in a panel below. When another OS or data is found, the default is **"Install beside it"** (dual
    boot, "Recommended" pill): the panel shows **Now / After** partition bars; the boundary between the shrunk partition (the largest
    NTFS, ext4 or exFAT one) and the new OcarinaOs partition on the After bar is the **slider handle** (44 px hit area), and two number
    fields ("Windows 11 keeps … GB", "OcarinaOs gets … GB") do the same by keyboard. Limits: the shrunk partition keeps its used
    space plus 20 GB; OcarinaOs gets at least 40 GB. NTFS bars show used space lighter than free space. Two notes sit under it:
    the boot menu (Limine) offers both systems, and the existing EFI system partition is reused, not reformatted. When the disk has
    free space, "Use the free space" is the default. **"Erase this disk"** is never pre-selected; choosing it shows
    Now (struck through) / After bars and the red confirmation ("I understand, erase this disk") that names the disk and what is lost, starts **unticked**,
    and keeps Next disabled with the hint "Tick “I understand, erase this disk” to continue" until it is ticked.
  - **"Manual partitioning"** (advanced: a quieter dashed card with an "Advanced" pill and a chevron that opens the editor): a partition editor
    on the chosen disk. Disk tabs at the top (one per disk, each with its own bar), toolbar buttons **New, Delete, Resize, Format, New partition table**
    (44 px high), the disk's bar with the selected partition outlined, and a table with partition (name and device), file system, size,
    used, mount point and label. Create, delete, resize and **format** partitions (ext4, FAT32, exFAT, NTFS, swap), set the
    mount point (`/`, `/home`, `/boot/efi`) and label, create a new GPT partition table. An amber strip ("Not ready to install yet")
    names what is missing (a root partition of at least 40 GB, the EFI partition's `/boot/efi` mount point, which also shows as an amber
    "Not set" in the table) and Next stays disabled until it is fixed. **Format** opens a small dialog: a file system dropdown whose options
    carry a one-line hint (ext4 "Linux, best for OcarinaOs", FAT32 "EFI partition, small USB sticks", exFAT "Large USB drives, any computer",
    NTFS "Shared with Windows", swap "Extra memory for OcarinaOs"), a label field, and, when the partition holds data, a red warning that
    names what is lost ("Deletes Windows 11 and 410 GB of files"); Cancel and a red "Format C:" button.
  - Nothing is written before Install on the Summary page; the Summary lists every planned disk change.
- **Privacy defaults page (U7 permissions):** one plain question per card with a one-line explanation: camera and microphone
  "Ask every time" by default (or Always allow, or Never; owner, 2026-12-12), location off, "Ask me before apps open my files" (macOS-style permission prompts for files,
  screen recording, contacts) on, error reports to us off. A sample prompt shows what an app's request looks like (Allow once / Always allow / Don't allow); every
  answer can be changed in Settings → Privacy & permissions. These answers are the **defaults for all apps**; each app can then be set separately there (per app, like macOS), and the page says so in one line under the questions.
- **Apps page:** the mockup uses generic Fluent icons, but the real wizard shows **each app's own icon**, taken at runtime from
  the app's package / AppStream metadata or the vendor's download. It is shown only to identify that app: it is not bundled
  in our icon set and is not used anywhere else in the shell.
- **Summary page:** every choice from the earlier pages in one list, each row with a "Change" link back to its page. The disk plan is a
  card at the top that lists every planned disk change (shrink "930 GB → 600 GB · files kept", new partitions with file system, mount point
  and size, formats, a reused EFI partition) and ends with what is not changed ("Nothing is erased. The WD Blue (“Games”) and the USB stick
  are not changed."). Only when a disk or partition will be erased does the card become a red banner naming what is lost (not the case in the
  default dual-boot mockup); the primary button says **Install** instead of Next.
- **Time zone page (like Linux installers):** a world map with the time-zone bands (soft slate land on a deep blue sea,
  the selected band glowing in the accent colour, its countries tinted, the chosen country brightest, a red pin on the city); clicking the map selects the
  nearest city, highlights its zone band and shows a tooltip ("Budapest, Hungary · CET (UTC+01:00) · 14:32"); a search
  field above the map finds cities and countries; region and city dropdowns below for keyboard users; the zone is
  pre-selected from the network (GeoIP) when online, otherwise from the language. Map data: Natural Earth (public
  domain) for land and borders, the IANA time zone database (public domain) for zones and cities.
- **Date and time page:** "Set time automatically" (NTP, on by default) and "Set time zone automatically" toggles; when
  off, a calendar and a time field; 24-hour or 12-hour clock from the region.
