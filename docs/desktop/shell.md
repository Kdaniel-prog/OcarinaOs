# Desktop shell

The desktop of [design/desktop-mockup.png](../design/desktop-mockup.png): the wallpaper with its icons, the centred
taskbar with Start, the tray, and the programs File Explorer ([file-explorer.md](file-explorer.md)), Settings
([settings.md](settings.md)) and Task Manager ([task-manager.md](task-manager.md)). Every part is an ordinary Wayland
client drawn by the toolkit ([compositor.md](compositor.md#toolkit)); the compositor only places the surfaces.

| Program | Source | Surface |
|---------|--------|---------|
| `ocarina-desktop` | `distribution/desktop/shell/desktop_icons/` | layer surface, `background` layer, exclusive zone -1 (the whole screen) |
| `ocarina-taskbar` | `distribution/desktop/shell/taskbar/` | layer surface, `top` layer, anchored bottom, left and right, 48 px high, exclusive zone 48 |
| `ocarina-files` | `distribution/desktop/file_explorer/` | `xdg_toplevel` |
| `ocarina-settings` | `distribution/desktop/settings/` | `xdg_toplevel` |
| `ocarina-task-manager` | `distribution/desktop/task_manager/` | `xdg_toplevel` |

The `desktop` and `taskbar` services start the first two after the compositor and after setup is over
(`after=compositor setup`, `restart=on-failure`): setup owns the screen while it runs, and an installed system has no
setup service, so it starts them at once ([setup-wizard.md](setup-wizard.md#services)). The others are
started from the taskbar, Start or the desktop. `distribution/wayland.mk` builds them, `distribution/image.mk` puts them in
`/usr/bin` and `limine.conf` loads them as boot modules, so the live system and an installed one have the same files.

## Shared modules
`distribution/desktop/shell/` holds, besides the two shell programs, the modules every desktop program links
(`SHELL_MODULE_SOURCES` in `wayland.mk`), one folder each:

- <a id="applications"></a>**applications/**: the programs from their freedesktop desktop entries in
  `/usr/share/applications` (`Name`, `Exec` without its field codes, `Icon`, `Keywords`; `NoDisplay` and `Hidden` skip an
  entry). The list is sorted by name for All apps and a second array by id for `bsearch`. A program starts with `fork`,
  `setsid` and `execvp`, its extra argument (a folder, a Settings page) appended. Our entries live in
  `applications/entries/` and ship as the `archive:applications` boot module, which the kernel unpacks. Their `Icon` is
  a Fluent icon name; others get a generic program icon.
  Pinned lists are lines of `/etc/ocarina/shell.conf`: `taskbar_pinned=ocarina-files ocarina-settings ocarina-task-manager ocarina-recycle-bin`
  and `start_pinned=...` (Start has the first three by default; the taskbar also pins the Recycle Bin, as
  [ui-design.md](ui-design.md) asks); ids that are not installed are skipped.
- <a id="session"></a>**session/**: the signed-in user, the first account of uid 1000 and up in `/etc/passwd` that the
  setup wizard made: full name, initials, home folder and account picture. The live system before the setup has none
  and uses "Ocarina User" with `/` as home.
- <a id="file-types"></a>**file_types/**: a file's icon and type name ("PNG image") from its extension, by binary search
  in a sorted table.
- <a id="file-operations"></a>**file_operations/**: copy (folders recursively; never into itself), move (`rename`, or
  copy and delete across file systems), delete (`nftw`, depth first) and the next free name ("Report (2).txt").
- <a id="recycle-bin"></a>**trash/**: the Recycle Bin as the [freedesktop.org Trash specification
  1.0](https://specifications.freedesktop.org/trash-spec/1.0/) lays it out, in `<home>/.local/share/Trash/`: `files/`
  holds the item, `info/<name>.trashinfo` its original path (URI-encoded) and deletion date, created with `O_EXCL` so two
  programs never take the same name. Restore refuses to overwrite an existing file; Empty deletes both halves.
- <a id="clock-format"></a>**clock_format/**: dates and times as `/etc/ocarina/clock.conf` asks (`clock_24_hour`, and
  `date_format` one of `iso`, `year_first_dots`, `day_first_dots`, `day_first_slashes`, `day_first_dashes`,
  `month_first`), which the setup wizard and Settings write.
- **settings_file/**: reading and writing one `key=value` line of the files under `/etc/ocarina`
  ([settings.md](settings.md#files)).
- **size_text/**: sizes as people read them ("4.2 KB", "1.6 GB").
- <a id="settings-pages"></a>**settings_pages/**: the Settings pages (argument, title, icon, search keywords), shared by
  Settings' navigation and the search flyout.
- **processor_name/**: the processor's name from the CPUID brand string, which user programs may read (the kernel has no
  `/proc/cpuinfo`); Settings › About and Task Manager show it.

<a id="accessibility"></a>Every program calls `toolkit_window_follow_accessibility`: it applies the text size, high
contrast and read aloud of `/etc/ocarina/accessibility.conf` (`text_scale`, `high_contrast`, `read_aloud`, `voice`,
`speech_speed`) at start and again whenever the file changes (inotify on `/etc/ocarina`), so a change in Settings reaches
every open window at once.

## Desktop
`ocarina-desktop` draws the wallpaper and the icons on the background layer: This PC, the Recycle Bin (empty or full
icon, from the Trash) and the items of `~/Desktop` (folders first, then by name), in columns from the top left like
Windows. A click selects, a double click or Enter opens (This PC and the Recycle Bin as `ocarina-files computer:` and
`ocarina-files trash:`, folders and files through File Explorer), F2 renames in place, Delete moves to the Recycle Bin,
F5 reloads, Tab moves between the icons. A right click opens the menus of
[design/desktop-context-menu-mockup.png](../design/desktop-context-menu-mockup.png) and
[design/file-context-menu-mockup.png](../design/file-context-menu-mockup.png): New folder, New text document, Refresh,
Open in File Explorer and Display settings on the background; Open, Rename and Move to Recycle Bin on an item; Open
and Empty Recycle Bin on the bin; Open and About this PC on This PC. inotify on `~/Desktop` and the Trash keeps the icons
current. The live system has no `~/Desktop` (home is `/`), so it shows only This PC and the Recycle Bin.

## Taskbar
`ocarina-taskbar` is the row of the mockup: the Start button (the logo), the search pill, the program buttons and the
tray on the right. The buttons are the pinned programs, then every other program with an open window, in the order
they opened. The Recycle Bin's button turns full and empty at once (inotify on the Trash). The window list comes from `zwlr_foreign_toplevel_management_v1`
([compositor.md](compositor.md#taskbar-protocols)), matched to desktop entries by app id. A running program has a
short grey mark under its button, the program in front a long accent one. A click starts the program, brings its
newest window forward, or minimizes it when it already is in front. On a narrow screen the search pill goes first.

A right click on a program button opens its menu: the program's name (another window), Pin to taskbar or Unpin from
taskbar (saved in `shell.conf`), and Close window or Close all windows. A right click on the empty taskbar offers Task
Manager. While a menu or Start is open the surface grows over the screen and takes the keyboard exclusively; it
shrinks back to its 48 px row when they close, so the rest of the screen gets the pointer again.

### Tray
The right end shows the keyboard layout ("HU", from `/run/ocarina/keyboard-layout`, which the compositor writes after
every switch), the network state (wired, wireless or none, from netlink link and address events) and the date and time
(`clock.conf`, again on every change). The tray redraws only when one of them really changed, not on every write to
`/run/ocarina` (init's PID files) or every netlink event. Each part opens its Settings page: keyboard, network, or date and time.

### Start menu
The Start button and a tap of the Windows key open the menu of
[design/start-menu-mockup.png](../design/start-menu-mockup.png): a search field, the Pinned grid (6 columns) with
"All apps", Recommended (the six newest files of Desktop, Documents, Downloads, Pictures, Music and Videos), and the
footer with the user's picture or initials and the power button (Sleep writes `mem` to `/sys/power/state`, Shut down
and Restart call `reboot`). All apps lists every program A to Z under its letter. Typing searches names and keywords
of the programs and the recent files; Enter starts the first program found. A right click on a program offers Pin to
Start or Unpin from Start, and Pin to taskbar or Unpin from taskbar. Escape closes the power menu, then the search,
then Start; a click beside the menu closes it.

### Search
The search pill and Win+S (the compositor hands the taskbar the Search key) open the flyout of
[design/search-flyout-mockup.png](../design/search-flyout-mockup.png): the search field, the filters All, Apps,
Documents, Settings and Folders, the results on the left (the top result first, then Apps, Settings, Documents and
Folders, five of each under All) and the chosen result on the right with Open and its actions: Pin to Start and Pin to
taskbar for a program, Open file location for a document or folder. Documents and folders come from the home folder,
read once when the flyout opens (5 folders deep, at most 4096 entries, hidden ones left out) and freed when it closes;
Settings pages match their title and keywords. A click chooses a result, a double click or Enter opens it, Up and Down
move the choice, Escape clears the field and then closes the flyout.

## Not done yet
Notifications, the Web filter of search (no browser yet), the quick settings flyout, widgets, the terminal, and dragging icons on the
desktop or to the taskbar.
