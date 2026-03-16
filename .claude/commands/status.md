Show the current development status of OcarinaOs.

Read and summarize:
1. README.md phase table — done vs planned
2. README.md "Desktop Roadmap" section — what is missing and why
3. List source files under kernel/desktop/, kernel/gui/, kernel/setup/, kernel/wm/ with one-line description
4. State the single most impactful next task to implement (based on the roadmap blocker list)

Format as a concise developer-actionable summary. Focus on the desktop development track.

Current phase: **16 — Interactive Windows**
Goal: keyboard routing to focused windows, interactive Terminal app, taskbar clock.

Key files for Phase 16:
- kernel/desktop/desktop.c  — event loop (add kbd routing to wm focused window)
- kernel/wm/wm.h/c          — add wm_focused_id() query
- kernel/desktop/apps.c     — upgrade Terminal app to receive kbd input
- kernel/desktop/desktop.c  — add clock draw to taskbar (uses tick_count / 100)
