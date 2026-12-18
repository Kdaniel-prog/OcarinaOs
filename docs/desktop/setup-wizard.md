# Setup wizard

`ocarina-setup` (`distribution/desktop/setup_wizard/`) is the full-screen first-boot wizard: a toolkit client of the
compositor ([compositor.md](compositor.md)), drawn like `design/setup-*-mockup.png` (design rules in
[ui-design.md](ui-design.md#setup-wizard-owner-2026-12-12-redesign-from-scratch)). The backlog ticket is UI-1.

## Files
| File | What |
|------|------|
| `main.c` | creates the window (scale from the text size answer) and runs the toolkit loop |
| `setup_wizard.h` | steps, `setup_wizard_t`, `setup_layout_t`, the page row `setup_page_t`, shared helpers |
| `navigation.c` | the page table, Back and Next, the toolkit draw and key handlers, the `[setup] page` log line |
| `frame.c` | wallpaper, window, sidebar (brand, step list, hints), the heading with the read-aloud control, the footer note, Back and Next |
| `parts.c` | pieces several pages draw: pills ("Recommended"), hint lines |
| `answers.h`, `answers.c` | every answer, its default and the files it is saved to |
| `page_<name>.c` | one page each: `page_language.c` (step 1), `page_edition.c` (step 7) |

## Pages and navigation
The sidebar always lists the 14 steps of the mockup (`setup_step_t`). The page table in `navigation.c` has one row per
step that has a page, indexed by the step; steps without a row are skipped by Back, Next and Enter, and their sidebar
entry stays a plain number. Done steps with a page are ticked and take you back when clicked.

A frame is: `navigation_apply` (a requested page change: the old page's `leave`, `setup_answers_save`, the new step) →
on a new page `toolkit_focus_reset`, its `enter` and the log line `[setup] page <N>: <step name>` → `setup_frame_draw`
(wallpaper, window, sidebar, heading) → the page's `draw` → `setup_frame_controls_draw` (Back, Next, the step list:
drawn last so Tab reaches the page first). Navigation is only requested during a frame (`wizard->requested_step`) and
applied before the next one, so a page never draws half of one frame.

Footer: Back appears when an earlier step has a page, Next when a later one has; Next is disabled while the page's
`can_continue` returns 0. Keys: the page's `key` hook sees every key the toolkit did not use first; then Enter is Next
(when allowed) and Ctrl+Alt+R reads the page aloud. Tab and Shift+Tab move over the focusable regions, Enter and Space
activate the focused one, the arrow keys move inside a radio group ([compositor.md](compositor.md#controls)).

The read-aloud button (top right of every page with a heading) and Ctrl+Alt+R call `setup_read_aloud`, which writes
`[setup] read aloud: Step N of 14. <title> <lead>` to the log until the voice service of UI-4 speaks it.

## Adding a page
1. Create `distribution/desktop/setup_wizard/page_<name>.c` with one exported row:
   ```c
   const setup_page_t setup_page_<name> = {
       .title = "Choose your keyboard layout",            /* the mockup's data-title; NULL: the page draws its own heading */
       .lead  = "Pick the layout printed on your keys, then type a few letters to check it.",
       .draw  = keyboard_draw,                           /* required */
       .key = keyboard_key, .can_continue = keyboard_can_continue, .enter = keyboard_enter, .leave = keyboard_leave,
   };
   ```
   Every hook except `draw` may be left out. `draw` gets `layout->body` (below the heading) and `layout->footer`;
   call `setup_footer_note(canvas, layout, icon, text)` for the note at the left of the footer.
2. Add `extern const setup_page_t setup_page_<name>;` to the page rows in `setup_wizard.h` and
   `[SETUP_STEP_<STEP>] = &setup_page_<name>,` to `pages[]` in `navigation.c`. When two branches add lines, keep both.
   Text never overlaps: measure wrapped text with `toolkit_text_height` / `toolkit_text_with_keys_height` (never one
   `toolkit_text_line_height` for text with a wrap width), advance by what `toolkit_draw_text` returns, and let rows of
   chips or words wrap at the available width. When the body is too short, shrink or leave out decoration (the
   Language page's logo), not text. Check the page in the 1280×800 window of `make run`, where the body is narrow.
3. Keep the page's view state (search text, scroll offset, the open sub-view) in a `static` struct inside the page file;
   only answers go into `setup_answers_t`.
4. Answers: add the fields the page sets to `setup_answers_t` (`answers.h`), their default to
   `setup_answers_initialize`, and a row with a `format` function to `answer_files[]` in `answers.c` (or extend the
   file that already holds the topic). Saving is automatic when the user leaves the page.
5. The Makefile picks up every `.c` file in the directory, and `tools/pack_icons.py` packs every `ic_fluent_*` name the
   sources use (the SVG must be in `docs/design/icons/`, rows in `SOURCES.md` and [CREDITS](../../CREDITS.md)).
6. Test: the log line `[setup] page <N>: <step name>` appears when the page opens. `make test` step 2 presses Enter on
   page 1 and expects the next page with a row (today `[setup] page 7: Personal or work`): whoever registers step 2
   changes that expected line in `tools/test/smoke_test.sh` to `[setup] page 2: Text size and voice`.

Sub-views of a step (the disk page's manual partitioning editor, the Format dialog) are state inside that step's page,
not extra table rows; they may live in their own files (`page_disk_manual.c`). Summary ("Install" instead of Next),
Progress and Done (no Back and Next, the read-aloud control in the footer) need a footer style field in
`setup_page_t`; the page that first needs it adds it.

## Answers
`setup_answers_t` holds every answer; `setup_answers_save` writes them whenever a page is left. Each file is written
beside the old one (`<path>.new`) and renamed over it, so a reader never sees half a file. The files are plain
`key=value` lines (UTF-8, no quoting, one setting per line) except where a standard format exists. The wizard runs in the
live session, so they land in the live root first; `ocarina-install` copies the whole root, so the installed system
gets them unchanged ([installer.md](installer.md)).

| File | Content | Set by |
|------|---------|--------|
| `/etc/locale.conf` | `LANG=hu_HU.UTF-8` (the systemd format glibc programs and the shell read) | Language |
| `/etc/ocarina/keyboard.conf` | `layout=hu` (XKB layout name) | the language's default until the Keyboard page |
| `/etc/timezone` | `Europe/Budapest` (IANA name, the Debian format) | the language's default until the Time zone page |
| `/etc/ocarina/accessibility.conf` | `text_scale=1.25` | Large by default until the Text size page |
| `/etc/ocarina/edition.conf` | `edition=personal` or `edition=work` | Personal or work |

Changing the language brings its keyboard layout and time zone (`setup_languages[]` in `page_language.c`), as the
welcome page's footer says. Fields the later pages add (planned names): `keyboard_variant`; `clock_automatic`,
`time_zone_automatic`, `clock_24_hour`, `date_format`; `network_skipped`; `read_aloud`, `voice`, `voice_speed`,
`high_contrast`, `reduce_motion`; `disk`, `disk_method`, `ocarina_size`, `erase_confirmed` and the manual partition
plan (used by Summary and Install, not saved to `/etc`); `full_name`, `user_name`, password hash (`crypt(3)` yescrypt or
SHA-512), `automatic_sign_in`, `password_hint`, `picture`; `camera`, `microphone`, `location`, `ask_before_files`,
`error_reports` (`/etc/ocarina/privacy.conf`); the chosen apps.

## Tests
`make test` step 2 ([testing.md](../testing.md)): `[setup] page 1: Language`, then QMP presses Enter, and the log must
show `[setup] answers saved` and the next registered page.
