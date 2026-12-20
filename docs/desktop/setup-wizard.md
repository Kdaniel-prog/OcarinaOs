# Setup wizard

`ocarina-setup` (`distribution/desktop/setup_wizard/`) is the full-screen first-boot wizard: a toolkit client of the
compositor ([compositor.md](compositor.md)), drawn like `design/setup-*-mockup.png` (design rules in
[ui-design.md](ui-design.md#setup-wizard-owner-2026-12-12-redesign-from-scratch)). The backlog ticket is UI-1.
Every page works with the keyboard (Tab, Shift+Tab, the arrow keys, Enter, Space), the mouse and touch, and every
answer is saved and applied while the wizard runs.

## Files
One folder per topic; the core stays at the top.
| Path | What |
|------|------|
| `main.c` | creates the window (scale, contrast and voice from the answers) and runs the toolkit loop |
| `setup_wizard.h` | steps, `setup_wizard_t`, `setup_layout_t`, the page row `setup_page_t`, shared helpers |
| `navigation.c` | the page table, Back and Next, the draw and key handlers, the `[setup] page` log line |
| `frame.c` | wallpaper, window, sidebar (brand, step list, hints), the heading with the read-aloud control, the footer |
| `parts.c` | pieces several pages draw: pills, hint lines, settings cards (`setup_card_*`), scrolled areas (`setup_scroll_*`), centred text, sizes |
| `answers.h`, `answers.c` | every answer, its default and the files it is saved to |
| `language/` | step 1, the language table `setup_languages[]` |
| `accessibility/` | step 2, text size, voice, contrast; `setup_accessibility_apply` |
| `keyboard/` | step 3 and the layout table reader `keyboard_layouts.c` |
| `clock/` | steps 4 and 5; the zone table (`time_zones.c`), regional formats, local time and the time daemon's status (`clock_settings.c`) |
| `network/` | step 6 |
| `edition/` | step 7 |
| `disk/` | step 8: disk scan and probe, plans, the partition bar, the manual editor and its dialogs |
| `account/` | step 9 and the account files (`account.c`) |
| `privacy/`, `apps/` | steps 10 and 11 (the app catalogue in `apps.c`) |
| `install/` | steps 12 to 14 and the installer child process (`installation.c`) |

## Pages and navigation
The sidebar lists the 14 steps of the mockup (`setup_step_t`); `pages[]` in `navigation.c` has a row for each. Done
steps are ticked and take you back when clicked. On a low screen (a 1366x768 laptop) the rows get shorter so all 14
stay above the hints.

A frame is: `navigation_apply` (a requested page change: the old page's `leave`, `setup_answers_save`,
`setup_accessibility_apply`, the new step) → on a new page `toolkit_focus_reset`, its `enter` and the log line
`[setup] page <N>: <step name>` → `setup_frame_draw` (wallpaper, window, sidebar, heading) → the page's `draw` →
`setup_frame_controls_draw` (Back, Next, the step list: drawn last so Tab reaches the page first). Navigation is only
requested during a frame (`wizard->requested_step`) and applied before the next one.

Keys: the page's `key` hook sees every key the toolkit did not use first; then Enter is Next (when allowed) and
Ctrl+Alt+R reads the page aloud. A text field does not take Enter, so typing a name and pressing Enter goes on.
Nor does the chosen item a page focuses first (the chosen keyboard layout) until Tab or a click moves the
focus, so Enter on the Keyboard page just opened is Next ([compositor.md](compositor.md#toolkit)).

### Footer styles
`setup_page_t.footer`: `SETUP_FOOTER_BACK_NEXT` (the default), `SETUP_FOOTER_INSTALL` (Summary: "Install" opens the
next page) and `SETUP_FOOTER_READ_ALOUD` (Install and Done: no way back, the read-aloud control instead of the buttons,
the step list is not clickable). Next is disabled while `can_continue` returns 0.

### Read aloud
The read-aloud button and Ctrl+Alt+R call `setup_read_aloud`: "Step N of 14. <title> <lead>" goes to the voice service
([voice.md](voice.md)) and to the log as `[setup] read aloud: ...`. With read aloud on (step 2), Tab and the arrow keys
also read the name of the focused control (`toolkit_next_t.name`).

## The pages
| Step | Page | What it saves and applies |
|------|------|---------------------------|
| 1 | Language | `/etc/locale.conf`; brings the language's keyboard layout and time zone |
| 2 | Text size and voice | text size (applied to the window at once, with a live preview), read aloud, voice (Anna, Berta, Imre with a sample each), speed, high contrast, reduce motion |
| 3 | Keyboard | a searchable list of the layout table, a test field and a drawing of the keyboard (keys that differ from US are tinted, the last key lights up); a second layout switched with Win+Space; each choice is saved, so the compositor applies it at once |
| 4 | Time zone | world map with zoom, search, the hour ruler and Region, City and Time zone lists; "Detected from your network" follows the time daemon while automatic |
| 5 | Date and time | big clock, automatic clock and zone, 12 or 24 hours, date format; a calendar and hour and minute fields set the system and hardware clock while the clock is manual |
| 6 | Network | wired interfaces and their state, Wi-Fi adapters; "Skip for now" |
| 7 | Personal or work | `edition.conf` |
| 8 | Disk | the disks, the method (beside, the whole disk, manual) and the [partition plan](#disk-page) |
| 9 | Account | name, user name (suggested from the name), password with a strength meter, automatic sign-in, hint, picture (8 built in, or a PNG or JPEG file from a disk) |
| 10 | Privacy | camera, microphone, location, file access and error reports defaults |
| 11 | Apps | the apps the first start installs; the Game Layer is always on |
| 12 | Summary | every answer with a Change link; the disk card says exactly what Install does and turns red when data is erased |
| 13 | Install | runs `ocarina-install` and shows its progress |
| 14 | Done | Restart now or Restart later |

Pages that can be taller than the window scroll (`setup_scroll_begin`/`end`: wheel, drag, and the keyboard focus is
kept in view) and show a thin bar at the right; text wraps instead of being cut, and cards stack their control under
the text when the column is narrow (`setup_card_fit`).

### Date and time
`clock_settings.c` keeps the regional formats (clock and date format, first weekday per language), local time in any
zone (`setup_local_time`) and the status of `ocarina-time-sync` ([time-sync.md](time-sync.md)). The pages call
`setup_time_sync_notify` after a change, which makes the daemon read the settings again.

### Time zone data
Built at build time by `distribution/time.mk` from release files checked by SHA-256 (`tools/fetch_release.sh`):
- IANA tzdata compiled by the host's `zic -b slim` (`tools/make_time_zones.py`), shipped as the `archive:zoneinfo`
  boot module and unpacked into `/usr/share/zoneinfo` ([filesystems.md](../kernel/filesystems.md#boot-archives)).
- `/usr/share/ocarina/time-zones.table`: one tab-separated row per zone of `zone.tab` (zone, country, latitude,
  longitude, standard offset in minutes, city, country name, CLDR time zone name, the zone the lists select), read once
  by `time_zones.c` and looked up by binary search.
- `/usr/share/ocarina/world-map.svg`: Natural Earth countries (`land:XX`) and the offset bands of
  `docs/design/world-timezones.svg` (`zone:<minutes>`), drawn once into an image; the page highlights the band and the
  countries of the chosen offset.

### Disk page
`disk_scan.c` reads `/sys/block` and each disk's partition table; `disk_probe.c` names the file systems and the systems
on them (Windows, Linux, "Setup is running from it"). The disk must hold a 40 GB root (`SETUP_ROOT_MINIMUM`); a page
with no such disk says so and offers "Look again". Methods: **Install beside** (into the largest free space, the split
dragged on the bar or typed), **Erase this disk** (asks for confirmation when data would be lost) and **Manual
partitioning** (new, delete, resize new partitions, format, new partition table; mount points `/`, `/home`,
`/boot/efi`, swap).

#### Disk answers
`disk`, `disk_method`, `ocarina_size` and `partition_plan` (`setup_partition_plan_t`: every partition of the disk with
its action, keep, create, format or delete) are not saved to `/etc`: Summary shows them and Install writes them as a
plan file for `ocarina-install --plan` ([installer.md](installer.md#partition-plan)).

### Account
`account.c` checks the user name (lower case, a letter first, not a system name), hashes the password with `crypt(3)`
yescrypt as soon as both fields match (the clear text never leaves the page), and writes `/etc/passwd`, `/etc/shadow`
(mode 0600), `/etc/group` (the user is in `sudo`), `/home/<user>`, `/etc/ocarina/sign-in.conf`
(`automatic_user=`) and `/var/lib/ocarina/accounts/<user>.conf` (`picture=`, `password_hint=`; a picture file is
copied as `<user>.png`). Log: `[setup] account <user> saved`.

### Privacy
`/etc/ocarina/privacy.conf` holds the defaults every app starts from in the permissions panel: `camera`, `microphone`
(`ask`, `allow` or `never`), `location` (`ask` or `never`), `files` (`ask` or `allow`) and `error_reports`.

### Apps
`apps.c` is the catalogue (identifier, name, icon, download and disk size). `/etc/ocarina/apps.conf` has one
`<identifier>=yes|no` line per app for the first-start installer.

### Install
`installation.c` writes the plan to `/run/ocarina/`, starts `/sbin/ocarina-install --plan <file> --configured
--progress 3` and reads its [progress stream](installer.md#progress-stream) and log from one pipe without blocking.
The page shows the steps, the percentage and the time left; a failure shows the installer's reason and a way back.
After `installed`, Done opens; Restart now runs `reboot`, and the installed system starts without the wizard.

## Services
Setup owns the screen and the keyboard until it is over, like the Windows first-boot setup: the `desktop` and
`taskbar` services ([shell.md](shell.md)) list `setup` in `after=`, and the `setup` service has `ready=notify`
([init.md](../kernel/init.md#service-files)). `ocarina-setup` writes its readiness line only when its window closes
normally (Restart later, or Alt+F4), so in the live session the shell starts after setup and never next to it; Restart
now reboots first. The descriptor is marked close-on-exec, so the installer setup starts never holds it. An installed
system has no `setup` service (`--configured`), and init treats a missing dependency as ready, so it boots straight
to the desktop. A system installed without the wizard (`ocarina.install=`, `--from-command-line`) keeps the service
and runs setup once before the desktop. Keeping the shell out of the live session also saves its RAM there.

## Answers
`setup_answers_t` holds every answer; `setup_answers_save` writes them whenever a page is left. Each file is written
beside the old one (`<path>.new`) and renamed over it, so a reader never sees half a file. The files are `key=value`
lines (UTF-8, one setting per line). The wizard runs in the live session, so they land in the live root first;
`ocarina-install` copies the whole root, so the installed system gets them unchanged.

| File | Content | Set by |
|------|---------|--------|
| `/etc/locale.conf` | `LANG=hu_HU.UTF-8` | Language |
| `/etc/ocarina/keyboard.conf` | `layout=hu,us` and `variant=,intl` (comma lists, [compositor.md](compositor.md#keyboard-layouts)) | Keyboard |
| `/etc/timezone`, `/etc/localtime` | the IANA name and the link to its zone file | Time zone |
| `/etc/ocarina/clock.conf` | `clock_automatic`, `time_zone_automatic`, `clock_24_hour`, `date_format`, `first_weekday` | Date and time |
| `/etc/ocarina/accessibility.conf` | `text_scale=1.25`, `read_aloud`, `voice=f1`, `speech_speed`, `high_contrast`, `reduce_motion` | Text size and voice |
| `/etc/ocarina/edition.conf` | `edition=personal` or `edition=work` | Personal or work |
| account files | see [Account](#account) | Account |
| `/etc/ocarina/privacy.conf` | see [Privacy](#privacy) | Privacy |
| `/etc/ocarina/apps.conf` | see [Apps](#apps) | Apps |

## Adding a page
1. Create `distribution/desktop/setup_wizard/<topic>/page_<name>.c` with one exported row:
   ```c
   const setup_page_t setup_page_<name> = {
       .title = "Choose your keyboard layout",            /* NULL: the page draws its own heading */
       .lead  = "Pick the layout printed on your keys, then type a few letters to check it.",
       .draw  = keyboard_draw,                           /* required */
       .key = keyboard_key, .can_continue = keyboard_can_continue, .enter = keyboard_enter, .leave = keyboard_leave,
   };
   ```
   Every hook except `draw` may be left out; `heading` replaces the title and lead for a sub-view, `back` lets Back
   close a sub-view first. `draw` gets `layout->body` (below the heading) and `layout->footer`; call
   `setup_footer_note(canvas, layout, icon, text)` for the note at the left of the footer.
2. Add `extern const setup_page_t setup_page_<name>;` to `setup_wizard.h` and the row to `pages[]` in `navigation.c`.
3. Text never overlaps or gets cut: measure wrapped text with `toolkit_text_height`, advance by what
   `toolkit_draw_text` returns, wrap rows of chips at the available width, and scroll a page that can be taller than the
   body. Check the page in the 1280×800 window of `make run`, where the body is narrow.
4. Keep the page's view state in a `static` struct inside the page file; only answers go into `setup_answers_t`, with a
   default in `setup_answers_initialize` and a `format` row in `answer_files[]` (`answers.c`).
5. The Makefile picks up every `.c` file below the folder, and `tools/pack_icons.py` packs every `ic_fluent_*` name the
   sources use (the SVG must be in `docs/design/icons/`, rows in `SOURCES.md` and [CREDITS](../../CREDITS.md)).

## Tests
- `make test` step 2 ([testing.md](../testing.md)): `[setup] page 1: Language`, then QMP presses Enter, and the log must
  show `[setup] answers saved` and `[setup] page 2: Text size and voice`.

### End-to-end test
`make test` step 38, `tools/test/system/setup_install_test.sh`: QEMU `q35` with OVMF, 1920×1080, an empty 64 GB
(sparse) virtio disk. QMP walks every page with the keyboard as a user would (Enter on most pages; on the Account page
it types the name "kovacs anna" and a password, Tab and Enter; on the Apps page it unticks Steam and ticks
LibreOffice), Install runs, Restart now reboots; the desktop and taskbar must not start in that live session
([Services](#services)). The host then checks the GPT (`sgdisk -v`), the ext4 root
(`e2fsck -fn`, clean), every answer file and the account in `/etc/passwd`, and boots the disk alone: the root is found
by PARTUUID, init starts the compositor, the wizard does not start again, and the desktop takes over: the desktop and
the taskbar map their layer surfaces, QMP taps the Windows key, moves the mouse over a Start tile and back (the screen above the
taskbar must come back pixel for pixel, [damage](compositor.md#damage)), types "task", "file" and "sett" into Start, and
Task Manager, File Explorer (at `/home/anna`) and Settings must start; Alt+F4 closes each, Win+S opens search, then the power button powers
off. `OCARINA_SETUP_SCREENSHOTS=<directory>` keeps a screenshot of every page and of each desktop step for comparing
with `docs/design`.

## Not done yet
- Joining a Wi-Fi network from the Network page: the default kernel only detects Wi-Fi adapters; scanning and joining
  need the Linux Wi-Fi stack on real cards (H7-3, ticket 3.6) and a shipped `wpa_supplicant`.
- "Take a photo" on the Account page: no camera (V4L2) support yet, so the button is disabled with "no camera found".
- Install beside needs free space: shrinking an NTFS or ext4 partition is not done
  ([installer.md](installer.md#what-is-left-inst-1-remainder)).
- Reduce motion is saved, but nothing animates yet.
