/*
 * kshell_win_extra.c — Phase 12 additions to the `win` command
 *
 * Drop-in replacement for the cmd_win() function in kshell.c.
 * Replace the existing cmd_win() with this version.
 *
 * New sub-commands:
 *   win minimize <id>   — minimise window (hides it, taskbar button stays)
 *   win maximize <id>   — maximise window to full desktop
 *   win restore  <id>   — restore minimised or maximised window
 *   win raise    <id>   — bring window to front (z-order)
 *   win lower    <id>   — send window to back  (z-order)
 *   win focus    <id>   — focus window
 *
 * All existing sub-commands (open / list / close) are preserved.
 */

/* ── Paste this function into kshell.c, replacing the existing cmd_win() ── */

static void cmd_win(const char *args) {
    while (*args == ' ') args++;

    /* ── open ── */
    if (ksh_strncmp(args, "open ", 5) == 0) {
        const char *title = args + 5;
        while (*title == ' ') title++;
        int n  = wm_count();
        int x  = 60 + n * 24;
        int y  = 80 + n * 24;
        int id = wm_open(title, x, y, 280, 160);
        if (id < 0) { fb_puts("  error: too many windows\n"); return; }
        fb_puts("  opened window id=");
        ksh_putdec((uint64_t)id);
        fb_putc('\n');
        return;
    }

    /* ── list ── */
    if (ksh_strcmp(args, "list") == 0) {
        int found = 0;
        for (int i = 0; i < WM_MAX_WINDOWS; i++) {
            window_t *w = wm_get_by_index(i);
            if (!w) continue;
            found = 1;
            fb_puts("  id=");  ksh_putdec((uint64_t)w->id);
            fb_puts("  \"");   fb_puts(w->title); fb_puts("\"");
            if (w->state == WM_STATE_MINIMIZED) fb_puts("  [minimized]");
            else if (w->state == WM_STATE_MAXIMIZED) fb_puts("  [maximized]");
            if (w->focused) fb_puts("  [focused]");
            fb_putc('\n');
        }
        if (!found) fb_puts("  (no windows)\n");
        return;
    }

    /* ── close ── */
    if (ksh_strncmp(args, "close ", 6) == 0) {
        uint64_t id = 0;
        const char *p = args + 6;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_close((int)id);
        fb_puts("  closed\n");
        return;
    }

    /* ── minimize ── */
    if (ksh_strncmp(args, "minimize ", 9) == 0) {
        uint64_t id = 0;
        const char *p = args + 9;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_minimize((int)id);
        fb_puts("  minimized\n");
        return;
    }

    /* ── maximize ── */
    if (ksh_strncmp(args, "maximize ", 9) == 0) {
        uint64_t id = 0;
        const char *p = args + 9;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_maximize((int)id);
        fb_puts("  maximized\n");
        return;
    }

    /* ── restore ── */
    if (ksh_strncmp(args, "restore ", 8) == 0) {
        uint64_t id = 0;
        const char *p = args + 8;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_restore((int)id);
        fb_puts("  restored\n");
        return;
    }

    /* ── raise ── */
    if (ksh_strncmp(args, "raise ", 6) == 0) {
        uint64_t id = 0;
        const char *p = args + 6;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_raise((int)id);
        fb_puts("  raised\n");
        return;
    }

    /* ── lower ── */
    if (ksh_strncmp(args, "lower ", 6) == 0) {
        uint64_t id = 0;
        const char *p = args + 6;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_lower((int)id);
        fb_puts("  lowered\n");
        return;
    }

    /* ── focus ── */
    if (ksh_strncmp(args, "focus ", 6) == 0) {
        uint64_t id = 0;
        const char *p = args + 6;
        while (*p >= '0' && *p <= '9') { id = id * 10 + (uint64_t)(*p - '0'); p++; }
        wm_raise((int)id);   /* raise implies focus */
        fb_puts("  focused\n");
        return;
    }

    fb_puts("  usage:\n");
    fb_puts("    win open <title>\n");
    fb_puts("    win list\n");
    fb_puts("    win close    <id>\n");
    fb_puts("    win minimize <id>\n");
    fb_puts("    win maximize <id>\n");
    fb_puts("    win restore  <id>\n");
    fb_puts("    win raise    <id>\n");
    fb_puts("    win lower    <id>\n");
    fb_puts("    win focus    <id>\n");
}