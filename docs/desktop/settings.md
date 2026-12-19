# Settings

`ocarina-settings [display | network | date-time | keyboard | accessibility | about]`
(`distribution/desktop/settings/`) is the Settings program of [design/settings-mockup.html](../design/settings-mockup.html)
and `design/settings-*-mockup.png`: a title bar, the user card, "Find a setting" and the page list on the left, the
page on the right. It opens the page it is given (the taskbar's tray opens keyboard, network and date-time) and prints
`[settings] showing <page>` for the boot tests. Every change is saved at once and every program follows it at once; there
is no Apply button.

| Page | Folder | What it does |
|------|--------|--------------|
| Display | `pages/display/` | the text and icon size (Standard, Large, Extra large), and the screen size the display driver chose |
| Network & internet | `pages/network/` | every adapter with its state and addresses (`getifaddrs`), read only |
| Time & language | `pages/time_language/` | the 24-hour clock, the date format, and two keyboard layouts (Win+Space switches) |
| Accessibility | `pages/accessibility/` | text size, high contrast, reduce motion, read aloud with its voice and speed, and Test voice |
| About | `pages/about/` | device name, processor, installed memory, edition and kernel |

`parts/` draws what every page shares: section titles, card rows with an icon, a title and a detail line, and the text
size choice that Display and Accessibility both show. "Find a setting" filters the page list by titles and keywords;
Enter opens the first match.

## Files
The settings are plain `key=value` lines in `/etc/ocarina/`, the same files the setup wizard writes
([setup-wizard.md](setup-wizard.md)). `settings_file/` in the shell's shared modules reads one key and writes one key,
keeping every other line, into a file beside the old one that is renamed over it, so a program that watches the folder
sees one complete change.

| File | Keys | Who follows it |
|------|------|----------------|
| `accessibility.conf` | `text_scale`, `high_contrast`, `reduce_motion`, `read_aloud`, `voice` (f1, f5, m4), `speech_speed` | every toolkit window ([shell.md](shell.md#accessibility)) |
| `clock.conf` | `clock_24_hour`, `date_format`, `clock_automatic`, `time_zone_automatic`, `first_weekday` | the tray, Start and File Explorer ([shell.md](shell.md#clock-format)) |
| `keyboard.conf` | `layout=hu,us`, `variant=,intl` | the compositor, through inotify ([compositor.md](compositor.md#keyboard-layouts)) |
| `shell.conf` | `taskbar_pinned`, `start_pinned` | the taskbar and Start ([shell.md](shell.md#applications)) |

A failed save shows its reason under the page title.

## Not done yet
The pages of the other mockups (Personalization and the taskbar, Apps, Privacy & security with the per-app
permissions, Windows Update's counterpart), Wi-Fi and Bluetooth controls, changing the screen resolution, and the
account and password page.
