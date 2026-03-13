Start or continue Phase 16: Interactive Windows for OcarinaOs.

Phase 16 goal: make the desktop feel like a real modern OS — every open window
can receive keyboard input, the Terminal app becomes a real interactive shell,
and the taskbar shows a live clock.

## Tasks (implement in order)

### 1. wm_focused_id() — query which window has focus
Add to kernel/wm/wm.h:
  int wm_focused_id(void);   /* returns id of focused window, or -1 */
Implement in kernel/wm/wm.c: scan wins[] for w->focused == 1.

### 2. Keyboard routing in desktop event loop
In kernel/desktop/desktop.c desktop_event_loop():
  - After kbd_poll() returns a char c:
    - Call wm_focused_id() → focused_id
    - If focused_id >= 0 AND focused window is NOT the main terminal:
        route c to that window's on_key callback
    - Else: kshell_feed(c)   (current behaviour for main terminal)
Add on_key field to window_t in kernel/wm/wm.h:
  void (*on_key)(void *userdata, char c);

### 3. Interactive Terminal app (apps.c)
Replace term2_draw() static display with a real interactive terminal:
  - Per-window kshell state (kshell_state_t struct in kshell.h)
  - on_key callback feeds char to per-window kshell
  - on_draw repaints the terminal buffer content
  - Use the existing textbox or a simple char grid like kernel/desktop/terminal.c

### 4. Taskbar clock
In kernel/desktop/desktop.c draw_taskbar():
  - Right-aligned: read tick_count (extern volatile uint64_t tick_count)
  - Format as  HH:MM:SS  using tick_count / 100 for seconds
  - Redraw clock area every second in the event loop (compare last_tick_sec)
  - Colour: COL_CLOCK_FG (already defined as 0x2A4A6A, make it brighter: 0x3A8ABB)

### 5. Focused window visual feedback
In wm.c draw_window(): when a window gains focus, briefly flash the border
  accent colour (already done via COL_BORDER_ACTIVE vs INACTIVE) — verify
  this redraws correctly when routing starts.

## Files to create/modify
- kernel/wm/wm.h         add on_key field + wm_focused_id()
- kernel/wm/wm.c         implement wm_focused_id()
- kernel/desktop/desktop.c  kbd routing + clock
- kernel/desktop/apps.c  interactive Terminal app

## Build & test after each step
  wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make 2>&1 | tail -5"
