/*
 * apps.c — OcarinaOs built-in applications  (Phase 13)
 *
 * Four apps, each implemented as a WM window with an on_draw callback:
 *
 *  Terminal   – opens a second independent terminal window (kshell inside)
 *  FileManager– lists /  contents from ramfs, click-to-open placeholder
 *  TextEditor – simple single-file editor: write <name> / cat <name>
 *  SysInfo    – neofetch-style panel with PCI device count, heap, uptime
 */

#include "apps.h"
#include "../wm/wm.h"
#include "terminal.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "platform/serial.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/shell/kshell.h"
#include "version.h"
#include <stdint.h>

extern volatile uint64_t tick_count;

/* ── Palette ─────────────────────────────────────────────────────────────── */
#define APP_BG       0x12121E
#define APP_FG       0xC8C8DC
#define APP_DIM      0x3A3A55
#define APP_ACCENT   0x0078D4
#define APP_GREEN    0x33CC77
#define APP_YELLOW   0xCCAA00
#define APP_RED      0xCC3333
#define APP_CYAN     0x00D4FF
#define APP_BORDER   0x1A1A2E

/* ── Tiny helpers (no libc) ──────────────────────────────────────────────── */
static int app_slen(const char *s) { int n=0; while(s[n]) n++; return n; }

static void app_putdec(char *buf, int *pos, uint64_t v) {
    if (v == 0) { buf[(*pos)++] = '0'; return; }
    char tmp[20]; int i = 0;
    while (v) { tmp[i++] = '0' + (int)(v % 10); v /= 10; }
    for (int j = i-1; j >= 0; j--) buf[(*pos)++] = tmp[j];
}

/* Draw a line of text inside a window body.
 * win_x/win_y = window top-left, line = 0-based line index */
static void wline(int win_x, int win_y, int line,
                  const char *text, uint32_t col) {
    int x = win_x + 8;
    int y = win_y + 28 + 6 + line * 12;   /* 28 = title bar, 6 = top pad */
    fb_draw_str_at(x, y, text, col, APP_BG);
}

static void wline_kv(int wx, int wy, int line,
                     const char *key, const char *val,
                     uint32_t kcol, uint32_t vcol) {
    char buf[128];
    int i = 0;
    for (int k = 0; key[k] && i < 60; k++) buf[i++] = key[k];
    buf[i++] = ' ';
    for (int k = 0; val[k] && i < 126; k++) buf[i++] = val[k];
    buf[i] = '\0';
    /* draw key part */
    int x = wx + 8;
    int y = wy + 28 + 6 + line * 12;
    fb_draw_str_at(x, y, key, kcol, APP_BG);
    fb_draw_str_at(x + app_slen(key) * 9, y, val, vcol, APP_BG);
    (void)buf;
}

/* ══════════════════════════════════════════════════════════════════════════ *
 * 1. TERMINAL APP  (interactive — Phase 16)                                 *
 * Has its own input buffer.  Typed chars echo in the window; Enter submits  *
 * the line to kshell_feed().  Output from commands appears in the main      *
 * terminal (main terminal owns the fb_putc hook).                           *
 * ══════════════════════════════════════════════════════════════════════════ */

#define TERM2_W    500
#define TERM2_H    280
#define TERM2_COLS  54
#define TERM2_ROWS  16

typedef struct {
    wm_window_t *win;
    char lines[TERM2_ROWS][TERM2_COLS + 1];
    int  nlines;
    char input[TERM2_COLS + 1];
    int  input_len;
} term2_state_t;

static term2_state_t g_term2;

static void term2_scroll(term2_state_t *s) {
    for (int i = 0; i < TERM2_ROWS - 1; i++) {
        int k = 0;
        while ((s->lines[i][k] = s->lines[i+1][k]) != '\0') k++;
    }
    s->lines[TERM2_ROWS-1][0] = '\0';
    if (s->nlines > 0) s->nlines--;
}

static void term2_append(term2_state_t *s, const char *str) {
    if (s->nlines >= TERM2_ROWS) term2_scroll(s);
    int row = (s->nlines < TERM2_ROWS) ? s->nlines : TERM2_ROWS - 1;
    int col = 0;
    for (int i = 0; str[i] && col < TERM2_COLS; i++) s->lines[row][col++] = str[i];
    s->lines[row][col] = '\0';
    if (s->nlines < TERM2_ROWS) s->nlines++;
}

static void term2_draw(void *ud);   /* forward */

static void term2_key(void *ud, char c) {
    term2_state_t *s = (term2_state_t *)ud;
    if (c == '\r' || c == '\n') {
        /* echo the command line into display buffer */
        char echo[TERM2_COLS + 4]; int ei = 0;
        echo[ei++] = '$'; echo[ei++] = ' ';
        for (int k = 0; s->input[k] && ei < TERM2_COLS + 1; k++) echo[ei++] = s->input[k];
        echo[ei] = '\0';
        term2_append(s, echo);
        /* submit to shared kshell */
        for (int k = 0; k < s->input_len; k++) kshell_feed(s->input[k]);
        kshell_feed('\n');
        s->input_len = 0; s->input[0] = '\0';
    } else if (c == '\b' || c == 127) {
        if (s->input_len > 0) { s->input_len--; s->input[s->input_len] = '\0'; }
    } else if (c >= 32 && s->input_len < TERM2_COLS) {
        s->input[s->input_len++] = c;
        s->input[s->input_len]   = '\0';
    }
    /* redraw immediately so user sees typed char */
    if (s->win) term2_draw(ud);
}

static void term2_draw(void *ud) {
    term2_state_t *s = (term2_state_t *)ud;
    wm_window_t *w = s->win;
    if (!w) return;
    int wx = w->x, wy = w->y;
    int body_y = wy + 29;
    int body_h = w->h - 31;

    gfx_fill_rect(wx+2, body_y, w->w-4, body_h, APP_BG);

    /* History lines */
    for (int i = 0; i < s->nlines && i < TERM2_ROWS - 1; i++)
        fb_draw_str_at(wx+8, body_y + 4 + i*12, s->lines[i], APP_FG, APP_BG);

    /* Input prompt bar at bottom */
    int input_y = body_y + body_h - 16;
    gfx_fill_rect(wx+2, input_y - 1, w->w-4, 15, 0x0D1A2E);
    char prompt[TERM2_COLS + 4]; int pi = 0;
    prompt[pi++] = '$'; prompt[pi++] = ' ';
    for (int k = 0; s->input[k] && pi < TERM2_COLS + 2; k++) prompt[pi++] = s->input[k];
    prompt[pi++] = '_';  /* cursor block */
    prompt[pi]   = '\0';
    fb_draw_str_at(wx+8, input_y+2, prompt, APP_CYAN, 0x0D1A2E);
}

int app_open_terminal(void) {
    int n = wm_window_count();
    wm_window_t *win = wm_open("Terminal", 80 + n*20, 60 + n*20, TERM2_W, TERM2_H, 0);
    if (!win) return -1;
    g_term2.win       = win;
    g_term2.nlines    = 0;
    g_term2.input_len = 0;
    g_term2.input[0]  = '\0';
    term2_append(&g_term2, "OcarinaOs Terminal  [Phase 16]");
    term2_append(&g_term2, "Click here to focus, then type.");
    term2_append(&g_term2, "Enter submits.  Output -> main term.");
    win->userdata = &g_term2;
    term2_draw(&g_term2);
    serial_puts("[App] Terminal window opened.\n");
    return win->id;
}

/* ══════════════════════════════════════════════════════════════════════════ *
 * 2. FILE MANAGER                                                           *
 * ══════════════════════════════════════════════════════════════════════════ */

#define FM_W 360
#define FM_H 280
#define FM_MAX_ENTRIES 16

typedef struct {
    wm_window_t *win;
    char    names[FM_MAX_ENTRIES][64];
    uint16_t types[FM_MAX_ENTRIES];
    int     count;
    int     selected;
} fm_state_t;

static fm_state_t g_fm;

static void fm_refresh(fm_state_t *s) {
    vnode_t *dir = (void*)0;
    if (vfs_lookup("/", &dir) != 0 || !dir) { s->count = 0; return; }
    s->count = 0;
    for (int i = 0; i < FM_MAX_ENTRIES; i++) {
        if (ramfs_readdir(dir, i, s->names[i], &s->types[i]) != 0) break;
        s->count++;
    }
}

static void fm_draw(void *ud) {
    fm_state_t *s = (fm_state_t *)ud;
    wm_window_t *w = s->win;
    if (!w) return;
    int wx = w->x, wy = w->y;

    gfx_fill_rect(wx+2, wy+29, w->w-4, w->h-31, APP_BG);

    /* Header */
    wline(wx, wy, 0, "  /  (root filesystem)", APP_CYAN);
    wline(wx, wy, 1, "  ──────────────────────────────", APP_DIM);

    /* Entries */
    for (int i = 0; i < s->count && i < 14; i++) {
        int selected = (i == s->selected);
        uint32_t bg  = selected ? 0x0D2E58 : APP_BG;
        uint32_t col = (s->types[i] == VFS_TYPE_DIR) ? APP_ACCENT : APP_FG;

        /* Highlight bar */
        if (selected)
            gfx_fill_rect(wx+4, wy+29+6+(i+2)*12-1, w->w-8, 12, bg);

        /* Icon + name */
        char line[68];
        int li = 0;
        line[li++] = ' ';
        line[li++] = (s->types[i] == VFS_TYPE_DIR) ? 'd' : '-';
        line[li++] = ' ';
        for (int k=0; s->names[i][k] && li<66; k++) line[li++]=s->names[i][k];
        if (s->types[i] == VFS_TYPE_DIR) line[li++]='/';
        line[li]='\0';

        int x = wx + 8;
        int y = wy + 28 + 6 + (i+2) * 12;
        fb_draw_str_at(x, y, line, col, bg);
    }

    if (s->count == 0)
        wline(wx, wy, 2, "  (empty)", APP_DIM);
}

int app_open_filemanager(void) {
    int n = wm_window_count();
    wm_window_t *win = wm_open("File Manager", 120 + n*20, 80 + n*20, FM_W, FM_H, 0);
    if (!win) return -1;
    g_fm.win      = win;
    g_fm.selected = 0;
    fm_refresh(&g_fm);
    win->userdata = &g_fm;
    fm_draw(&g_fm);
    serial_puts("[App] File Manager opened.\n");
    return win->id;
}

/* ══════════════════════════════════════════════════════════════════════════ *
 * 3. TEXT EDITOR                                                            *
 * Shows contents of last written file.  Type in kshell:                    *
 *   write myfile.txt Hello World                                            *
 * then open Text Editor to see it.                                         *
 * ══════════════════════════════════════════════════════════════════════════ */

#define TE_W  460
#define TE_H  300
#define TE_MAX_LINES 20
#define TE_LINE_LEN  56

typedef struct {
    wm_window_t *win;
    char filename[64];
    char lines[TE_MAX_LINES][TE_LINE_LEN+1];
    int  line_count;
    int  dirty;          /* 1 = needs reload */
} te_state_t;

static te_state_t g_te;

static void te_load(te_state_t *s, const char *path) {
    s->line_count = 0;
    vnode_t *vn = (void*)0;
    if (vfs_open(path, VFS_O_RDONLY, &vn) != 0 || !vn) return;

    char buf[512]; int64_t n; uint64_t off = 0;
    int cur_line = 0, cur_col = 0;
    s->lines[0][0] = '\0';

    while ((n = vfs_read(vn, buf, off, sizeof(buf)-1)) > 0) {
        buf[n] = '\0';
        for (int i = 0; i < (int)n && cur_line < TE_MAX_LINES; i++) {
            char c = buf[i];
            if (c == '\n') {
                s->lines[cur_line][cur_col] = '\0';
                cur_line++; cur_col = 0;
                if (cur_line < TE_MAX_LINES) s->lines[cur_line][0] = '\0';
            } else if (cur_col < TE_LINE_LEN) {
                s->lines[cur_line][cur_col++] = c;
                s->lines[cur_line][cur_col]   = '\0';
            }
        }
        off += (uint64_t)n;
    }
    s->line_count = cur_line + (cur_col > 0 ? 1 : 0);
    vfs_close(vn);
    s->dirty = 0;
}

static void te_draw(void *ud) {
    te_state_t *s = (te_state_t *)ud;
    wm_window_t *w = s->win;
    if (!w) return;
    int wx = w->x, wy = w->y;

    gfx_fill_rect(wx+2, wy+29, w->w-4, w->h-31, APP_BG);

    /* Header bar */
    gfx_fill_rect(wx+2, wy+29, w->w-4, 14, 0x0D1A2E);
    fb_draw_str_at(wx+8, wy+33, s->filename[0] ? s->filename : "(no file)",
                   APP_CYAN, 0x0D1A2E);
    fb_draw_str_at(wx+w->w-90, wy+33,
                   s->dirty ? "[modified]" : "[saved]",
                   s->dirty ? APP_YELLOW : APP_DIM, 0x0D1A2E);

    /* Line numbers + content */
    if (s->line_count == 0) {
        wline(wx, wy, 2, "  (empty file — use: write <name> <text>)", APP_DIM);
        return;
    }
    for (int i = 0; i < s->line_count && i < 16; i++) {
        int x = wx + 8;
        int y = wy + 28 + 16 + i * 12;
        /* line number */
        char lnum[4]; int li = 0;
        app_putdec(lnum, &li, (uint64_t)(i+1));
        lnum[li]='\0';
        fb_draw_str_at(x, y, lnum, APP_DIM, APP_BG);
        /* content */
        fb_draw_str_at(x + 27, y, s->lines[i], APP_FG, APP_BG);
    }
}

int app_open_texteditor(void) {
    int n = wm_window_count();
    wm_window_t *win = wm_open("Text Editor", 100 + n*20, 70 + n*20, TE_W, TE_H, 0);
    if (!win) return -1;
    g_te.win   = win;
    g_te.dirty = 0;

    /* Try to open boot.log as default file */
    const char *def = "boot.log";
    int k=0; while(def[k]) { g_te.filename[k]=def[k]; k++; } g_te.filename[k]='\0';
    te_load(&g_te, "/boot.log");

    win->userdata = &g_te;
    te_draw(&g_te);
    serial_puts("[App] Text Editor opened.\n");
    return win->id;
}

/* ══════════════════════════════════════════════════════════════════════════ *
 * 4. SYSTEM INFO                                                            *
 * ══════════════════════════════════════════════════════════════════════════ */

#define SI_W  400
#define SI_H  300

typedef struct { wm_window_t *win; } si_state_t;
static si_state_t g_si;

/* PCI count stored from boot_flow scan — we re-scan here for freshness */
static int si_pci_count = 0;
static char si_pci_names[8][20];

static void si_scan_pci(void) {
    si_pci_count = 0;
    /* Inline minimal PCI read */
    static const char *known[][2] = {
        {"Host Bridge",  "\x06\x00"},
        {"ISA Bridge",   "\x06\x01"},
        {"VGA Display",  "\x03\x00"},
        {"Ethernet",     "\x02\x00"},
        {"Audio",        "\x04\x01"},
        {"USB",          "\x0C\x03"},
        {"SATA",         "\x01\x06"},
        {"IDE",          "\x01\x01"},
        {(void*)0, (void*)0}
    };

    /* Just check which of the known devices appear by probing PCI config */
    for (int bus=0; bus<4 && si_pci_count<8; bus++) {
        for (int dev=0; dev<32 && si_pci_count<8; dev++) {
            uint32_t addr = 0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)|8;
            uint32_t cr; uint32_t id;
            __asm__ volatile("outl %0,%1"::"a"(0x80000000u|((uint32_t)bus<<16)|((uint32_t)dev<<11)),"Nd"((uint16_t)0xCF8));
            __asm__ volatile("inl %1,%0":"=a"(id):"Nd"((uint16_t)0xCFC));
            if ((id & 0xFFFF) == 0xFFFF) continue;
            __asm__ volatile("outl %0,%1"::"a"(addr),"Nd"((uint16_t)0xCF8));
            __asm__ volatile("inl %1,%0":"=a"(cr):"Nd"((uint16_t)0xCFC));
            uint8_t cls = (uint8_t)(cr>>24), sub=(uint8_t)(cr>>16);
            const char *name = "Device";
            for (int k=0; known[k][0]; k++) {
                if ((uint8_t)known[k][1][0]==cls && (uint8_t)known[k][1][1]==sub) {
                    name=known[k][0]; break;
                }
            }
            /* copy name */
            int ni=0;
            while(name[ni] && ni<19) { si_pci_names[si_pci_count][ni]=name[ni]; ni++; }
            si_pci_names[si_pci_count][ni]='\0';
            si_pci_count++;
        }
    }
}

static void si_draw(void *ud) {
    si_state_t *s = (si_state_t *)ud;
    wm_window_t *w = s->win;
    if (!w) return;
    int wx = w->x, wy = w->y;

    gfx_fill_rect(wx+2, wy+29, w->w-4, w->h-31, APP_BG);

    /* ASCII art logo — small ocarina shape */
    wline(wx, wy,  0, "   ___           _             ___  ", APP_CYAN);
    wline(wx, wy,  1, "  / _ \\ ___  __ _| |_ _ _  __ _/ _ \\ ___ ", APP_CYAN);
    wline(wx, wy,  2, " | (_) / __/ _` | '_| ' \\/ _` | (_) (_-< ", 0x0066AA);
    wline(wx, wy,  3, "  \\___/\\___\\__,_|_| |_||_\\__,_|\\___//__/ ", 0x004488);
    wline(wx, wy,  4, "  ─────────────────────────────────────", APP_DIM);

    /* Key-value info */
    wline_kv(wx, wy, 5,  "OS:       ", OS_NAME " " OS_VERSION_STR, APP_DIM, APP_FG);
    wline_kv(wx, wy, 6,  "Kernel:   ", "x86_64 ring-0 hybrid", APP_DIM, APP_FG);
    wline_kv(wx, wy, 7,  "Boot:     ", "Limine UEFI/BIOS", APP_DIM, APP_FG);
    wline_kv(wx, wy, 8,  "Shell:    ", "kshell (ring-0)", APP_DIM, APP_FG);
    wline_kv(wx, wy, 9,  "Pers:     ", "Linux / Windows / macOS", APP_DIM, APP_FG);

    /* Uptime */
    char ubuf[32]; int ui=0;
    app_putdec(ubuf, &ui, tick_count/100); ubuf[ui++]='s'; ubuf[ui]='\0';
    wline_kv(wx, wy, 10, "Uptime:   ", ubuf, APP_DIM, APP_GREEN);

    /* Heap */
    uint64_t used, free_b, total;
    heap_stats(&used, &free_b, &total);
    char hbuf[32]; int hi=0;
    app_putdec(hbuf, &hi, used/1024); hbuf[hi++]='K'; hbuf[hi++]='B'; hbuf[hi]='\0';
    wline_kv(wx, wy, 11, "Heap:     ", hbuf, APP_DIM, APP_YELLOW);

    /* PCI count */
    char pbuf[8]; int pi=0;
    app_putdec(pbuf, &pi, (uint64_t)si_pci_count); pbuf[pi]='\0';
    wline_kv(wx, wy, 12, "PCI devs: ", pbuf, APP_DIM, APP_FG);

    /* Colour palette dots */
    int dy = wy + 28 + 6 + 13 * 12;
    uint32_t cols[] = {0xFF4444,0xFF8800,0xFFCC00,0x33CC55,0x00D4FF,0x4488FF,0x9944FF,0xFF44AA};
    for (int i=0;i<8;i++) gfx_fill_rect(wx+8+i*14, dy, 12, 8, cols[i]);
}

int app_open_sysinfo(void) {
    int n = wm_window_count();
    wm_window_t *win = wm_open("System Info", 140 + n*20, 90 + n*20, SI_W, SI_H, 0);
    if (!win) return -1;
    g_si.win = win;
    si_scan_pci();
    win->userdata = &g_si;
    si_draw(&g_si);
    serial_puts("[App] System Info opened.\n");
    return win->id;
}