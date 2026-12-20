# File Explorer

`ocarina-files [folder | file | computer: | trash:]` (`distribution/desktop/file_explorer/`) is the Windows 11 File
Explorer for the desktop shell ([shell.md](shell.md)): tabs, an address bar with breadcrumbs, a search box, a command
bar, the navigation pane, the content in details or grid view, and a status bar. It opens the home folder, the folder
it is given, or the folder of a file with that file selected, and prints `[files] showing <path>` for the boot tests.

| Folder | What |
|--------|------|
| `listing/` | what one location holds (below) |
| `tabs/` | the tab strip in the title bar, opening, closing and switching tabs, and each tab's back and forward history |
| `toolbar/` | Back, Forward, Up and Refresh, the breadcrumbs, the search box and the command bar |
| `navigation_pane/` | Home, the standard folders that exist, the drives with their usage bars, This PC and the Recycle Bin |
| `content/` | the details table, the folder and drive cards, the grid tiles, selection, the item and background menus |
| `operations/` | open, copy, cut, paste, rename, new folder and file, Recycle Bin and delete for good |
| `dialogs/` | Delete for good, Empty Recycle Bin and Properties |

## Locations
- **A folder:** its entries, folders first, then sorted by name, date, type or size (either direction); hidden files
  (a leading dot) stay hidden. Folder cards count their items only when first shown. The search box filters the
  shown entries as you type. inotify on the folder reloads it on any change, keeping the selection by name (binary
  search in the sorted list).
- **This PC** (`computer:`): the system drive and every mounted disk under `/mnt` from `/proc/self/mounts`, with
  `statvfs` sizes, named like Windows: "OcarinaOs (C:)", then "Local disk sdb1 (D:)" and on.
- **Recycle Bin** (`trash:`): the items of the freedesktop Trash ([shell.md](shell.md#recycle-bin)) with their original
  location and deletion date; the command bar offers Restore (Restore all when nothing is selected), Delete and Empty
  Recycle Bin.

"Runs as" in the details view says which personality would start a file: Windows for a PE (`MZ`) program, Linux for an
ELF one, read from the first bytes.

## Using it
- **Mouse and touch:** a click selects, Ctrl+click adds or removes, Shift+click selects a range, a double click opens.
  A click on a breadcrumb goes there; a click beside the breadcrumbs lets you type a path. A right click opens the menu
  of [design/file-context-menu-mockup.png](../design/file-context-menu-mockup.png) on an item (Open, Cut, Copy,
  Rename, Move to Recycle Bin, Properties; Restore, Delete for good and Properties in the Recycle Bin) or the background
  (New folder, New text document, Paste, Refresh; Empty Recycle Bin and Refresh in the Recycle Bin). Sort and View are
  menus of the command bar.
- **Keys:** the arrows move in the list, cards and tiles; Enter opens; Alt+Left, Alt+Right, Alt+Up and Backspace go
  back, forward and up; Ctrl+A, Ctrl+C, Ctrl+X and Ctrl+V; Ctrl+Shift+N makes a folder; F2 renames in place; Delete
  moves to the Recycle Bin, Shift+Delete deletes for good after a question; Ctrl+L edits the address, Ctrl+F or Ctrl+E
  searches; F5 or Ctrl+R reloads; Ctrl+T, Ctrl+W and Ctrl+Tab open, close and switch tabs; Alt+Enter shows Properties;
  Esc clears the selection. The keys of a text field (Delete, the arrows, Ctrl+C) stay with the field while it has the
  focus.
- **Opening:** a folder opens in the same tab; an ELF program starts; a Windows program starts through
  `/usr/bin/wine` when it is installed; other files say in the status bar that no program opens them yet.
- **Copy and move:** Cut and Copy write the paths to `$XDG_RUNTIME_DIR/ocarina-clipboard` ("cut" or "copy" on the first
  line), so another File Explorer window or the desktop can paste them. Paste runs in a child process that reports
  over a pipe, so a big copy never freezes the window; a name that exists gets " (2)". A cut is a move: `rename`, or
  copy and delete across file systems.
- **Read aloud:** the list says the location and the count when it takes the focus, and the item under the cursor as it
  moves.

## Not done yet
Dragging files, the preview and details panes, file thumbnails, compressed folders, and a "Share" command.
