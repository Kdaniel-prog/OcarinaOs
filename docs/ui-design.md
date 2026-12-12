# Ocarina UI design system

A Windows 11-style layout (centered taskbar, Start menu, rounded windows, translucent surfaces) with our **own** visual
identity. We don't copy Microsoft brand assets: no Windows logo, no Segoe UI font, no Windows wallpapers or icons.
We use openly licensed fonts and icons instead.

**The UI must look like these mockups** (layout, colours, spacing, icon style): [desktop](design/desktop-mockup.png) · [Start menu + quick settings](design/start-menu-mockup.png).
Source: [design/desktop-mockup.html](design/desktop-mockup.html). Render it with headless Chrome at 1920x1080; add `#start` to the URL for the Start menu view.
The toolkit is written in Rust (`tiny-skia` for 2D drawing, `fontdue` for glyph rasterizing).

## Logo
Official OcarinaOs logo: [design/ocarina-logo-source.png](design/ocarina-logo-source.png). It shows a glowing blue-purple
ocarina on a rounded dark tile, 1672x941 with a dark background. It is used for the Start button on the taskbar, the boot
splash and the setup wizard. In phase U1, crop it to the square tile and export the sizes the shell needs
(16, 20, 24, 32, 48, 256 px, RGBA). The source stays here.

## Assets (open licenses)
| Asset | Choice | License |
|-------|--------|---------|
| UI font | Inter (body), Inter Display (titles) | SIL OFL |
| Monospace font | JetBrains Mono | SIL OFL |
| Icons | Ready-made **CC0** sets only, never drawn by us: [cc0-fluent-icons](https://github.com/luisrguerra/cc0-fluent-icons) (Fluent style, freedesktop names) first, [Tango](https://en.wikipedia.org/wiki/Tango_Desktop_Project) (public domain from 0.8.90) as fallback. Keep the source URL and licence of every icon in `assets/icons/SOURCES.md` | CC0 / public domain |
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
| Taskbar | 48 px high, acrylic. Start, search, pinned and running apps centered (left alignment optional). Running indicator is a pill under the icon. System tray right: network, volume, battery, clock/date, notifications |
| Start menu | Search box, pinned app grid (6 columns), "Recommended" recent files, user avatar + power button |
| File Explorer | Tabs, address bar with breadcrumbs, navigation pane (Home, Desktop, Documents, Downloads, drives), icon/details views, right-click context menu |
| Window chrome | Title bar with app icon + title, minimize/maximize/close (close turns red on hover). Snap layouts on hovering maximize. Drag to an edge to snap |
| Quick settings | Wi-Fi, Bluetooth, airplane mode, do not disturb, night light, app permissions; brightness + volume sliders; network status line |
| Notifications | Toasts bottom-right, notification center with calendar |
| Settings | Left navigation (System, Network, Personalization, Apps, Accounts, Privacy, Update), cards on the right |
| Task Manager | Processes tagged Linux / Windows / Native, with CPU, memory, disk and network graphs |

## Rendering rules
- Every surface is drawn by the compositor or by client apps in userspace. Nothing is drawn in the kernel.
- Blur is computed once per wallpaper change for static backgrounds (cached), not every frame. This keeps idle CPU near 0.
- Text uses anti-aliased glyph atlases (grayscale AA, gamma-correct), cached per size.
- Scale with the display: 100/125/150/200% scaling. Lay everything out in logical pixels.

## Accessibility: friendly for older users (owner, 2026-12-12)
- **Bigger by default:** the setup wizard asks for the text and icon size: Standard, Large (default, 125%) or Extra large
  (150%). The setting scales fonts, icons, the taskbar height and hit targets together. Minimum hit target 44×44 logical px.
- Icon sizes at Large: taskbar 32 px, desktop 64 px, Start menu grid 48 px, Explorer list 24 px.
- **Read aloud:** every control exposes its role, name and state in an accessibility tree. A screen reader service reads
  the focused control and selected text through Piper (hotkey, plus "Read aloud" in context menus). Prefer the AT-SPI
  protocol so Orca and GTK/Qt apps work unchanged.
- High-contrast theme, contrast of at least 4.5:1 for all text, keyboard access to everything, no information by colour alone.
- Respect "reduce motion" and keep notifications on screen until dismissed when the setting asks for it.
