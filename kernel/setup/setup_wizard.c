/*
 * setup_wizard.c — OcarinaOs First-Run Setup Wizard  (Phase 15)
 *
 * Full-screen modal wizard shown before the desktop on first boot.
 * Draws directly to the framebuffer — no WM, no compositor needed.
 *
 * Pages:
 *   0  Welcome          — "Let's get started"
 *   1  Username         — text input field
 *   2  Keyboard Layout  — 4 selectable cards (US / HU / DE / FR)
 *   3  Date & Time      — 5 numeric fields, Tab/Up/Down to edit
 *   4  Done             — summary + "Start OcarinaOs" button
 *
 * Returns to caller (boot_flow.c) when the user clicks "Start OcarinaOs"
 * or presses Enter on the Done page.
 *
 * No nested functions (kernel stack has no executable trampoline support).
 * All per-page mutable state is held in file-scope statics.
 */

#include "setup_wizard.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/serial.h"
#include "../../hal/kbd.h"
#include "../../hal/mouse.h"
#include "../../hal/kbd_layout.h"
#include <stdint.h>

/* ── Global config ────────────────────────────────────────────────────────── */
user_config_t g_user_config = {
    .username   = "",
    .kbd_layout = "us",
    .year  = 2026, .month = 3,  .day    = 13,
    .hour  = 12,   .minute = 0,
    .completed  = 0,
};

/* ── Palette ──────────────────────────────────────────────────────────────── */
#define W_BG          0x07090F
#define W_PANEL_BG    0x0C1420
#define W_PANEL_BOR   0x19304A
#define W_PANEL_HEAD  0x091628
#define W_ACCENT      0x00D4FF
#define W_ACCENT_DIM  0x004466
#define W_ACCENT_GLOW 0x002233
#define W_TEXT        0xC8D8F0
#define W_TEXT_MUTED  0x3A5070
#define W_TEXT_HINT   0x1C3452
#define W_INPUT_BG    0x081420
#define W_INPUT_BOR   0x1C3858
#define W_INPUT_BORF  0x009ABB   /* focused border */
#define W_BTN_BG      0x101C2C
#define W_BTN_HOVER   0x182A40
#define W_BTN_PRESS   0x08121E
#define W_BTN_BOR     0x1E3C5C
#define W_BTN_FG      0xA8C0D8
#define W_PRI_BG      0x003A55  /* primary button (Next / Get Started) */
#define W_PRI_HOVER   0x004A6A
#define W_PRI_FG      0x00E4FF
#define W_GREEN       0x00A86B
#define W_GREEN_DIM   0x003A24
#define W_SEL_BG      0x091E34  /* selected card bg */
#define W_SEL_BOR     0x009ABB  /* selected card border */
#define W_DOT_OFF     0x182E48
#define W_DOT_ON      0x00D4FF
#define W_ERR         0xBB3322

/* ── Panel geometry ───────────────────────────────────────────────────────── */
#define PANEL_W      580
#define PANEL_H      440
#define PANEL_HDR_H   68
#define NUM_PAGES      5

/* ── Screen & panel position (set in setup_wizard_run) ───────────────────── */
static int g_sw, g_sh;
static int g_px, g_py;   /* panel top-left */

/* ══════════════════════════════════════════════════════════════════════════
 * String / number helpers (no libc in kernel)
 * ══════════════════════════════════════════════════════════════════════════ */
static int wz_slen(const char *s) {
    int n = 0; while (s[n]) n++; return n;
}

static void wz_scopy(char *dst, const char *src, int max) {
    int i = 0;
    while (i < max - 1 && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int wz_streq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

static void wz_itoa(int v, char *buf) {
    if (v == 0) { buf[0] = '0'; buf[1] = '\0'; return; }
    int neg = (v < 0); if (neg) v = -v;
    int i = 0; char tmp[12];
    while (v) { tmp[i++] = '0' + v % 10; v /= 10; }
    int j = 0;
    if (neg) buf[j++] = '-';
    for (int k = i - 1; k >= 0; k--) buf[j++] = tmp[k];
    buf[j] = '\0';
}

/* Zero-pad integer to 2 digits */
static void wz_itoa2(int v, char *buf) {
    buf[0] = '0' + (v / 10) % 10;
    buf[1] = '0' + v % 10;
    buf[2] = '\0';
}

/* Append src to dst (dst must be large enough) */
static void wz_strcat(char *dst, const char *src) {
    int n = wz_slen(dst);
    wz_scopy(dst + n, src, 128 - n);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Scaled character / string drawing  (same trick as boot_flow.c)
 * ══════════════════════════════════════════════════════════════════════════ */
static void wz_draw_char_scaled(int x, int y, char c,
                                 uint32_t fg, uint32_t bg, int scale) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    uint64_t  sw    = fb_get_width();
    uint64_t  sh    = fb_get_height();

    /* Render the 8×8 glyph into row 0 of the framebuffer as a scratch area */
    fb_draw_char_at(0, 0, c, fg, bg);

    for (int row = 0; row < 8 && (uint64_t)(y + row * scale) < sh; row++)
        for (int col = 0; col < 8 && (uint64_t)(x + col * scale) < sw; col++) {
            uint32_t px = ((uint32_t *)(base + (uint64_t)row * pitch))[col];
            for (int dy = 0; dy < scale; dy++)
                for (int dx = 0; dx < scale; dx++) {
                    int fx = x + col * scale + dx;
                    int fy = y + row * scale + dy;
                    if ((uint64_t)fx < sw && (uint64_t)fy < sh)
                        ((uint32_t *)(base + (uint64_t)fy * pitch))[fx] = px;
                }
        }

    /* Restore scratch row 0 to background colour */
    for (int row = 0; row < 8; row++)
        for (int col = 0; col < 8; col++)
            ((uint32_t *)(base + (uint64_t)row * pitch))[col] = bg;
}

static void wz_draw_str_scaled(int x, int y, const char *s,
                                uint32_t fg, uint32_t bg, int scale) {
    for (; *s; s++) {
        wz_draw_char_scaled(x, y, *s, fg, bg, scale);
        x += 8 * scale + scale;
    }
}

/* Pixel width of a string at the given scale */
static int wz_str_scaled_w(const char *s, int scale) {
    int n = wz_slen(s);
    return n > 0 ? n * (8 * scale + scale) - scale : 0;
}

/* ══════════════════════════════════════════════════════════════════════════
 * Panel chrome — drawn at the start of each page
 * ══════════════════════════════════════════════════════════════════════════ */
static void draw_panel_frame(void) {
    /* ── Full-screen dark background with subtle dot grid ── */
    gfx_fill_rect(0, 0, g_sw, g_sh, W_BG);
    for (int y = 0; y < g_sh; y += 24)
        for (int x = 0; x < g_sw; x += 24)
            gfx_fill_rect(x, y, 1, 1, 0x0B1220);

    /* ── Panel drop shadow ── */
    gfx_fill_rect(g_px + 5, g_py + 5, PANEL_W, PANEL_H, 0x020407);

    /* ── Panel body ── */
    gfx_fill_rect(g_px, g_py, PANEL_W, PANEL_H, W_PANEL_BG);
    gfx_draw_rect(g_px, g_py, PANEL_W, PANEL_H, W_PANEL_BOR);

    /* ── Header band ── */
    gfx_fill_rect(g_px + 1, g_py + 1, PANEL_W - 2, PANEL_HDR_H, W_PANEL_HEAD);
    gfx_fill_rect(g_px + 1, g_py + PANEL_HDR_H, PANEL_W - 2, 1, W_PANEL_BOR);

    /* ── Left accent bar (full height = accent, header only = bright) ── */
    gfx_fill_rect(g_px,     g_py, 3, PANEL_H,     W_ACCENT_DIM);
    gfx_fill_rect(g_px,     g_py, 3, PANEL_HDR_H, W_ACCENT);

    /* ── OS name in header (scale-2) ── */
    int hx = g_px + 16;
    int hy = g_py + (PANEL_HDR_H - 8 * 2) / 2;
    wz_draw_str_scaled(hx, hy, "OcarinaOs", W_ACCENT, W_PANEL_HEAD, 2);

    /* ── "Setup Assistant" subtitle next to name ── */
    const char *sub = "Setup Assistant";
    int sx = hx + wz_str_scaled_w("OcarinaOs", 2) + 14;
    int sy = hy + 9;
    fb_draw_str_at(sx, sy, sub, W_TEXT_MUTED, W_PANEL_HEAD);

    /* ── Decorative top-right corner mark ── */
    gfx_fill_rect(g_px + PANEL_W - 20, g_py + 1, 19, 2, W_ACCENT_DIM);
    gfx_fill_rect(g_px + PANEL_W - 2,  g_py + 1, 1, 20, W_ACCENT_DIM);
}

/* ── Progress dots ────────────────────────────────────────────────────────── */
static void draw_progress_dots(int page) {
    int dot_r   = 4;
    int dot_gap = 16;
    int total_w = NUM_PAGES * dot_r * 2 + (NUM_PAGES - 1) * (dot_gap - dot_r * 2);
    int dx = g_px + (PANEL_W - total_w) / 2;
    int dy = g_py + PANEL_H - 22;

    for (int i = 0; i < NUM_PAGES; i++) {
        if (i == page) {
            /* Active dot: wider pill */
            gfx_fill_rect(dx - 2, dy - dot_r, dot_r * 2 + 4, dot_r * 2, W_DOT_ON);
            gfx_draw_rect(dx - 2, dy - dot_r, dot_r * 2 + 4, dot_r * 2, W_ACCENT);
        } else {
            gfx_fill_ellipse(dx + dot_r, dy, dot_r, dot_r, W_DOT_OFF);
        }
        dx += dot_gap;
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Button helpers
 * ══════════════════════════════════════════════════════════════════════════ */
typedef struct {
    int         x, y, w, h;
    const char *text;
    int         primary;   /* 1 = cyan/accent style */
} wz_btn_t;

static void draw_wz_btn(const wz_btn_t *b, int hovered, int pressed) {
    uint32_t bg, fg, bor;
    if (b->primary) {
        bg  = pressed ? W_BTN_PRESS  : hovered ? W_PRI_HOVER  : W_PRI_BG;
        fg  = W_PRI_FG;
        bor = hovered || pressed ? W_ACCENT : W_INPUT_BORF;
    } else {
        bg  = pressed ? W_BTN_PRESS  : hovered ? W_BTN_HOVER  : W_BTN_BG;
        fg  = W_BTN_FG;
        bor = hovered || pressed ? W_INPUT_BORF : W_BTN_BOR;
    }

    gfx_fill_rect(b->x, b->y, b->w, b->h, bg);
    gfx_draw_rect(b->x, b->y, b->w, b->h, bor);

    /* Top-edge shine */
    if (!pressed)
        gfx_fill_rect(b->x + 1, b->y + 1, b->w - 2, 1,
                      b->primary ? 0x005577 : 0x1C2E42);

    int tw = wz_slen(b->text) * 9;
    int tx = b->x + (b->w - tw) / 2;
    int ty = b->y + (b->h - 8) / 2;
    if (pressed) { tx++; ty++; }
    fb_draw_str_at(tx, ty, b->text, fg, bg);
}

static int btn_hit(const wz_btn_t *b, int mx, int my) {
    return mx >= b->x && mx < b->x + b->w &&
           my >= b->y && my < b->y + b->h;
}

/* ── Mouse edge detection ─────────────────────────────────────────────────── */
static int mouse_press_edge(int *prev) {
    int cur = (int)(mouse_get_buttons() & 1);
    int edge = cur && !*prev;
    *prev = cur;
    return edge;
}

/* ── Tiny spin — just enough to pace the loop without blocking IRQs ─────── */
static void wz_pause(void) {
    for (volatile int i = 0; i < 15000; i++) __asm__ volatile("pause");
}

/* ── Cursor update (call each frame when mouse moves) ───────────────────── */
static void update_cursor(int *lx, int *ly) {
    int mx = mouse_get_x(), my = mouse_get_y();
    if (mx != *lx || my != *ly) {
        gfx_cursor_move(mx, my);
        *lx = mx; *ly = my;
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Input field drawing
 * ══════════════════════════════════════════════════════════════════════════ */
static void draw_input_field(int x, int y, int w, int h,
                              const char *text, const char *placeholder,
                              int focused, int cursor_pos) {
    uint32_t bg  = W_INPUT_BG;
    uint32_t bor = focused ? W_INPUT_BORF : W_INPUT_BOR;

    gfx_fill_rect(x, y, w, h, bg);
    gfx_draw_rect(x, y, w, h, bor);
    if (focused) {
        /* Inner glow ring */
        gfx_draw_rect(x + 1, y + 1, w - 2, h - 2, W_ACCENT_GLOW);
    }

    int ty = y + (h - 8) / 2;
    int tx = x + 10;
    int len = wz_slen(text);

    if (len == 0 && !focused) {
        fb_draw_str_at(tx, ty, placeholder, W_TEXT_HINT, bg);
    } else {
        fb_draw_str_at(tx, ty, text, W_TEXT, bg);
        if (focused) {
            /* Blinking-style cursor bar */
            int cx = tx + cursor_pos * 9;
            gfx_fill_rect(cx, ty - 1, 1, 10, W_ACCENT);
        }
    }
}

/* Feed one char into a text buffer. Returns 1 if Enter pressed. */
static int input_feed(char *buf, int *len, int max_len, int c) {
    if (c == '\r' || c == '\n') return 1;
    if (c == 0x08 || c == 0x7F) {       /* Backspace */
        if (*len > 0) { (*len)--; buf[*len] = '\0'; }
    } else if (c >= 0x20 && c < 0x7F) {
        if (*len < max_len - 1) { buf[(*len)++] = (char)c; buf[*len] = '\0'; }
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════════════════
 * Page 0 — Welcome
 * ══════════════════════════════════════════════════════════════════════════ */
static int page_welcome(void) {
    draw_panel_frame();
    draw_progress_dots(0);

    int cx = g_px + PANEL_W / 2;
    int ty = g_py + PANEL_HDR_H + 28;

    /* Big title */
    const char *title = "Welcome";
    int tw = wz_str_scaled_w(title, 3);
    wz_draw_str_scaled(cx - tw / 2, ty, title, W_ACCENT, W_PANEL_BG, 3);

    /* Decorative underline */
    gfx_fill_rect(cx - 80, ty + 34, 160, 1, W_ACCENT_DIM);
    gfx_fill_rect(cx - 28, ty + 34,  56, 1, W_ACCENT);

    const char *sub = "Let's set up your OcarinaOs system.";
    fb_draw_str_at(cx - wz_slen(sub) * 9 / 2, ty + 46, sub, W_TEXT_MUTED, W_PANEL_BG);

    /* Feature list */
    int lx = g_px + 72;
    int ly = ty + 78;
    fb_draw_str_at(lx, ly,      "This wizard will guide you through:", W_TEXT_MUTED, W_PANEL_BG);
    fb_draw_str_at(lx + 10, ly + 18, "Creating your user account",      0x4A8AAA,    W_PANEL_BG);
    fb_draw_str_at(lx + 10, ly + 32, "Choosing your keyboard layout",   0x4A8AAA,    W_PANEL_BG);
    fb_draw_str_at(lx + 10, ly + 46, "Setting the date and time",       0x4A8AAA,    W_PANEL_BG);

    /* Accent dots beside list items */
    gfx_fill_ellipse(lx + 2, ly + 22, 2, 2, W_ACCENT_DIM);
    gfx_fill_ellipse(lx + 2, ly + 36, 2, 2, W_ACCENT_DIM);
    gfx_fill_ellipse(lx + 2, ly + 50, 2, 2, W_ACCENT_DIM);

    /* Version watermark */
    fb_draw_str_at(lx, ly + 74, "OcarinaOs v0.15  Phase 15", W_TEXT_HINT, W_PANEL_BG);

    /* Get Started button */
    wz_btn_t btn = { cx - 84, g_py + PANEL_H - 58, 168, 32, "Get Started", 1 };
    draw_wz_btn(&btn, 0, 0);

    int prev_btn = 0, hov = 0;
    int lmx = mouse_get_x(), lmy = mouse_get_y();

    for (;;) {
        update_cursor(&lmx, &lmy);
        int mx = mouse_get_x(), my = mouse_get_y();

        int new_hov = btn_hit(&btn, mx, my);
        if (new_hov != hov) { hov = new_hov; draw_wz_btn(&btn, hov, 0); }

        if (mouse_press_edge(&prev_btn) && hov) {
            draw_wz_btn(&btn, 1, 1); wz_pause(); return 1;
        }

        int c = kbd_poll();
        if (c == '\r' || c == '\n') return 1;

        wz_pause();
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Page 1 — Username
 * ══════════════════════════════════════════════════════════════════════════ */

/* Mutable state (reset each time page_username is entered) */
static char p1_buf[64];
static int  p1_len;

#define P1_FX   (g_px + 60)
#define P1_FY   (g_py + PANEL_HDR_H + 118)
#define P1_FW   (PANEL_W - 120)
#define P1_FH   32

static void p1_draw_static(void) {
    draw_panel_frame();
    draw_progress_dots(1);

    int cx = g_px + PANEL_W / 2;
    int ty = g_py + PANEL_HDR_H + 26;

    const char *title = "Your Account";
    int tw = wz_str_scaled_w(title, 2);
    wz_draw_str_scaled(cx - tw / 2, ty, title, W_ACCENT, W_PANEL_BG, 2);

    const char *sub = "Choose a username for your account.";
    fb_draw_str_at(cx - wz_slen(sub) * 9 / 2,
                   ty + 22, sub, W_TEXT_MUTED, W_PANEL_BG);

    fb_draw_str_at(P1_FX, P1_FY - 14, "Username", W_TEXT_MUTED, W_PANEL_BG);

    const char *hint = "Lowercase letters and numbers, no spaces.";
    fb_draw_str_at(P1_FX, P1_FY + P1_FH + 8, hint, W_TEXT_HINT, W_PANEL_BG);
}

static void p1_draw_input(int show_error) {
    draw_input_field(P1_FX, P1_FY, P1_FW, P1_FH,
                     p1_buf, "e.g.  alice", 1, p1_len);

    /* Clear error area, then optionally show it */
    gfx_fill_rect(P1_FX, P1_FY + P1_FH + 24, P1_FW, 10, W_PANEL_BG);
    if (show_error && p1_len == 0)
        fb_draw_str_at(P1_FX, P1_FY + P1_FH + 24,
                       "Username cannot be empty.", W_ERR, W_PANEL_BG);
}

static int page_username(void) {
    /* Initialise from saved config */
    wz_scopy(p1_buf, g_user_config.username, 64);
    p1_len = wz_slen(p1_buf);

    wz_btn_t btn_next = { g_px + PANEL_W - 142, g_py + PANEL_H - 58, 122, 32, "Next",  1 };
    wz_btn_t btn_back = { g_px + 20,            g_py + PANEL_H - 58, 82,  32, "Back",  0 };

    p1_draw_static();
    p1_draw_input(0);
    draw_wz_btn(&btn_next, 0, 0);
    draw_wz_btn(&btn_back, 0, 0);

    int prev_btn = 0, hov_n = 0, hov_b = 0;
    int lmx = mouse_get_x(), lmy = mouse_get_y();

    for (;;) {
        update_cursor(&lmx, &lmy);
        int mx = mouse_get_x(), my = mouse_get_y();

        int nn = btn_hit(&btn_next, mx, my);
        int nb = btn_hit(&btn_back, mx, my);
        if (nn != hov_n || nb != hov_b) {
            hov_n = nn; hov_b = nb;
            draw_wz_btn(&btn_next, hov_n, 0);
            draw_wz_btn(&btn_back, hov_b, 0);
        }

        if (mouse_press_edge(&prev_btn)) {
            if (hov_n) {
                if (p1_len == 0) { p1_draw_input(1); }
                else { wz_scopy(g_user_config.username, p1_buf, 64); return 1; }
            }
            if (hov_b) return 0;
        }

        int c = kbd_poll();
        if (c != -1) {
            if (c == '\r' || c == '\n') {
                if (p1_len == 0) { p1_draw_input(1); }
                else { wz_scopy(g_user_config.username, p1_buf, 64); return 1; }
            } else {
                input_feed(p1_buf, &p1_len, 64, c);
                p1_draw_input(0);
            }
        }

        wz_pause();
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Page 2 — Keyboard Layout
 * ══════════════════════════════════════════════════════════════════════════ */

static const struct {
    const char *id;
    const char *name;
    const char *sample;  /* sample key sequence to display */
    const char *region;
} kbd_layouts[4] = {
    { "us", "US QWERTY",  "qwerty / @#$",    "English (United States)" },
    { "hu", "HU 101",     "qwertz / \xF3\xFA\xF6", "Magyar (Hungary)"   },
    { "de", "DE QWERTZ",  "qwertz / \xE4\xF6\xFC", "Deutsch (Germany)"  },
    { "fr", "FR AZERTY",  "azerty / \xE9\xE0\xF9", "Francais (France)"  },
};

static int p2_sel;

#define P2_CARD_W   ((PANEL_W - 80 - 14) / 2)
#define P2_CARD_H   68
#define P2_GRID_X   (g_px + 40)
#define P2_GRID_Y   (g_py + PANEL_HDR_H + 88)
#define P2_CARD_GAP 14

static int p2_cx(int i) {
    return P2_GRID_X + (i & 1) * (P2_CARD_W + P2_CARD_GAP);
}
static int p2_cy(int i) {
    return P2_GRID_Y + (i >> 1) * (P2_CARD_H + 12);
}

static void p2_draw_card(int i, int selected) {
    int cx = p2_cx(i), cy = p2_cy(i);
    uint32_t bg  = selected ? W_SEL_BG  : W_INPUT_BG;
    uint32_t bor = selected ? W_SEL_BOR : W_INPUT_BOR;

    gfx_fill_rect(cx, cy, P2_CARD_W, P2_CARD_H, bg);
    gfx_draw_rect(cx, cy, P2_CARD_W, P2_CARD_H, bor);
    if (selected) {
        gfx_draw_rect(cx + 1, cy + 1, P2_CARD_W - 2, P2_CARD_H - 2, W_ACCENT_GLOW);
        /* Check indicator */
        gfx_fill_ellipse(cx + P2_CARD_W - 14, cy + 12, 7, 7, W_ACCENT_DIM);
        gfx_draw_ellipse(cx + P2_CARD_W - 14, cy + 12, 7, 7, W_ACCENT);
        /* Simplified tick inside circle */
        int ox = cx + P2_CARD_W - 14, oy = cy + 12;
        gfx_fill_rect(ox - 4, oy + 1, 3, 2, W_ACCENT);
        gfx_fill_rect(ox - 2, oy + 2, 2, 2, W_ACCENT);
        gfx_fill_rect(ox,     oy - 1, 2, 5, W_ACCENT);
    }

    /* Layout name */
    int nx = cx + 12, ny = cy + 10;
    wz_draw_str_scaled(nx, ny, kbd_layouts[i].name,
                       selected ? W_ACCENT : W_TEXT, bg, 1);

    /* Sample characters */
    fb_draw_str_at(nx, ny + 18, kbd_layouts[i].sample,
                   selected ? 0x4A9ABB : 0x2E5070, bg);

    /* Region */
    fb_draw_str_at(nx, ny + 32, kbd_layouts[i].region,
                   selected ? 0x3A7A98 : W_TEXT_HINT, bg);
}

static int page_keyboard(void) {
    /* Init selection from config */
    p2_sel = 0;
    for (int i = 0; i < 4; i++)
        if (wz_streq(g_user_config.kbd_layout, kbd_layouts[i].id)) { p2_sel = i; break; }

    wz_btn_t btn_next = { g_px + PANEL_W - 142, g_py + PANEL_H - 58, 122, 32, "Next",  1 };
    wz_btn_t btn_back = { g_px + 20,            g_py + PANEL_H - 58, 82,  32, "Back",  0 };

    /* Static chrome */
    draw_panel_frame();
    draw_progress_dots(2);

    int cx2 = g_px + PANEL_W / 2;
    int ty  = g_py + PANEL_HDR_H + 22;
    const char *title = "Keyboard Layout";
    int tw = wz_str_scaled_w(title, 2);
    wz_draw_str_scaled(cx2 - tw / 2, ty, title, W_ACCENT, W_PANEL_BG, 2);

    const char *sub = "Choose the layout that matches your keyboard.";
    fb_draw_str_at(cx2 - wz_slen(sub) * 9 / 2, ty + 24, sub, W_TEXT_MUTED, W_PANEL_BG);

    for (int i = 0; i < 4; i++) p2_draw_card(i, i == p2_sel);
    draw_wz_btn(&btn_next, 0, 0);
    draw_wz_btn(&btn_back, 0, 0);

    int prev_btn = 0, hov_n = 0, hov_b = 0;
    int lmx = mouse_get_x(), lmy = mouse_get_y();

    for (;;) {
        update_cursor(&lmx, &lmy);
        int mx = mouse_get_x(), my = mouse_get_y();

        int nn = btn_hit(&btn_next, mx, my);
        int nb = btn_hit(&btn_back, mx, my);
        if (nn != hov_n || nb != hov_b) {
            hov_n = nn; hov_b = nb;
            draw_wz_btn(&btn_next, hov_n, 0);
            draw_wz_btn(&btn_back, hov_b, 0);
        }

        if (mouse_press_edge(&prev_btn)) {
            if (hov_n) {
                wz_scopy(g_user_config.kbd_layout, kbd_layouts[p2_sel].id, 8);
                kbd_set_layout(kbd_layouts[p2_sel].id);
                return 1;
            }
            if (hov_b) return 0;

            /* Card click */
            for (int i = 0; i < 4; i++) {
                int ccx = p2_cx(i), ccy = p2_cy(i);
                if (mx >= ccx && mx < ccx + P2_CARD_W &&
                    my >= ccy && my < ccy + P2_CARD_H) {
                    if (p2_sel != i) {
                        int old = p2_sel; p2_sel = i;
                        p2_draw_card(old, 0);
                        p2_draw_card(p2_sel, 1);
                    }
                    break;
                }
            }
        }

        /* Arrow key selection */
        int c = kbd_poll();
        if (c == '\r' || c == '\n') {
            wz_scopy(g_user_config.kbd_layout, kbd_layouts[p2_sel].id, 8);
            kbd_set_layout(kbd_layouts[p2_sel].id);
            return 1;
        }

        wz_pause();
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Page 3 — Date & Time
 * ══════════════════════════════════════════════════════════════════════════ */

static int p3_vals[5];   /* year, month, day, hour, minute */
static int p3_focus;

static const int p3_min[5] = { 2020,  1,  1,  0,  0 };
static const int p3_max[5] = { 2099, 12, 31, 23, 59 };
static const char *p3_label[5] = { "Year", "Month", "Day", "Hour", "Min" };

#define P3_FW  76
#define P3_FH  40

static int p3_total_w(void) {
    return 5 * P3_FW + 4 * 10;
}
static int p3_field_x0(void) {
    return g_px + (PANEL_W - p3_total_w()) / 2;
}
static int p3_fy(void) {
    return g_py + PANEL_HDR_H + 122;
}

static void p3_draw_field(int i, int focused) {
    int fx  = p3_field_x0() + i * (P3_FW + 10);
    int fy  = p3_fy();
    uint32_t bg  = W_INPUT_BG;
    uint32_t bor = focused ? W_INPUT_BORF : W_INPUT_BOR;

    gfx_fill_rect(fx, fy, P3_FW, P3_FH, bg);
    gfx_draw_rect(fx, fy, P3_FW, P3_FH, bor);
    if (focused)
        gfx_draw_rect(fx + 1, fy + 1, P3_FW - 2, P3_FH - 2, W_ACCENT_GLOW);

    /* Value text */
    char vbuf[8]; wz_itoa(p3_vals[i], vbuf);
    int  vw = wz_slen(vbuf) * 9;
    int  vx = fx + (P3_FW - vw) / 2;
    int  vy = fy + (P3_FH - 8) / 2;
    fb_draw_str_at(vx, vy, vbuf, focused ? W_ACCENT : W_TEXT, bg);

    /* Label below field */
    int lw  = wz_slen(p3_label[i]) * 9;
    int lx  = fx + (P3_FW - lw) / 2;
    gfx_fill_rect(fx, fy + P3_FH + 2, P3_FW, 10, W_PANEL_BG);
    fb_draw_str_at(lx, fy + P3_FH + 2, p3_label[i], W_TEXT_MUTED, W_PANEL_BG);

    /* Up / down arrow hint */
    uint32_t arr_col = focused ? W_ACCENT : W_TEXT_HINT;
    gfx_fill_rect(fx + P3_FW / 2 - 2, fy - 10, 5, 1, arr_col);
    gfx_fill_rect(fx + P3_FW / 2 - 1, fy - 12, 3, 1, arr_col);
    gfx_fill_rect(fx + P3_FW / 2,     fy - 14, 1, 1, arr_col);
    gfx_fill_rect(fx + P3_FW / 2 - 2, fy + P3_FH + 16, 5, 1, arr_col);
    gfx_fill_rect(fx + P3_FW / 2 - 1, fy + P3_FH + 18, 3, 1, arr_col);
    gfx_fill_rect(fx + P3_FW / 2,     fy + P3_FH + 20, 1, 1, arr_col);
}

static int page_datetime(void) {
    /* Initialise from config */
    p3_vals[0] = g_user_config.year;
    p3_vals[1] = g_user_config.month;
    p3_vals[2] = g_user_config.day;
    p3_vals[3] = g_user_config.hour;
    p3_vals[4] = g_user_config.minute;
    p3_focus   = 0;

    wz_btn_t btn_next = { g_px + PANEL_W - 142, g_py + PANEL_H - 58, 122, 32, "Next",  1 };
    wz_btn_t btn_back = { g_px + 20,            g_py + PANEL_H - 58, 82,  32, "Back",  0 };

    draw_panel_frame();
    draw_progress_dots(3);

    int cx3 = g_px + PANEL_W / 2;
    int ty  = g_py + PANEL_HDR_H + 22;
    const char *title = "Date & Time";
    int tw = wz_str_scaled_w(title, 2);
    wz_draw_str_scaled(cx3 - tw / 2, ty, title, W_ACCENT, W_PANEL_BG, 2);

    const char *sub  = "Tab: next field    Up / Down or click arrows: change value";
    fb_draw_str_at(cx3 - wz_slen(sub) * 9 / 2, ty + 26, sub, W_TEXT_MUTED, W_PANEL_BG);

    /* Separator between Day and Hour (time vs date) */
    int sep_x = p3_field_x0() + 3 * (P3_FW + 10) - 8;
    int sep_y = p3_fy() + (P3_FH - 8) / 2;
    fb_draw_str_at(sep_x, sep_y, ":", W_TEXT_MUTED, W_PANEL_BG);

    for (int i = 0; i < 5; i++) p3_draw_field(i, i == p3_focus);
    draw_wz_btn(&btn_next, 0, 0);
    draw_wz_btn(&btn_back, 0, 0);

    int prev_btn = 0, hov_n = 0, hov_b = 0;
    int lmx = mouse_get_x(), lmy = mouse_get_y();

    for (;;) {
        update_cursor(&lmx, &lmy);
        int mx = mouse_get_x(), my = mouse_get_y();

        int nn = btn_hit(&btn_next, mx, my);
        int nb = btn_hit(&btn_back, mx, my);
        if (nn != hov_n || nb != hov_b) {
            hov_n = nn; hov_b = nb;
            draw_wz_btn(&btn_next, hov_n, 0);
            draw_wz_btn(&btn_back, hov_b, 0);
        }

        if (mouse_press_edge(&prev_btn)) {
            if (hov_n) {
                g_user_config.year   = p3_vals[0];
                g_user_config.month  = p3_vals[1];
                g_user_config.day    = p3_vals[2];
                g_user_config.hour   = p3_vals[3];
                g_user_config.minute = p3_vals[4];
                return 1;
            }
            if (hov_b) return 0;

            /* Click on field → focus */
            int fx0 = p3_field_x0(), fy0 = p3_fy();
            for (int i = 0; i < 5; i++) {
                int fx = fx0 + i * (P3_FW + 10);
                /* Arrow up */
                if (mx >= fx && mx < fx + P3_FW && my >= fy0 - 15 && my < fy0) {
                    int old = p3_focus; p3_focus = i;
                    if (p3_vals[i] < p3_max[i]) p3_vals[i]++;
                    if (old != i) p3_draw_field(old, 0);
                    p3_draw_field(i, 1);
                    break;
                }
                /* Arrow down */
                if (mx >= fx && mx < fx + P3_FW &&
                    my >= fy0 + P3_FH + 14 && my < fy0 + P3_FH + 24) {
                    int old = p3_focus; p3_focus = i;
                    if (p3_vals[i] > p3_min[i]) p3_vals[i]--;
                    if (old != i) p3_draw_field(old, 0);
                    p3_draw_field(i, 1);
                    break;
                }
                /* Field body */
                if (mx >= fx && mx < fx + P3_FW && my >= fy0 && my < fy0 + P3_FH) {
                    if (p3_focus != i) {
                        int old = p3_focus; p3_focus = i;
                        p3_draw_field(old, 0); p3_draw_field(i, 1);
                    }
                    break;
                }
            }
        }

        int c = kbd_poll();
        if (c != -1) {
            if (c == '\t') {
                int old = p3_focus; p3_focus = (p3_focus + 1) % 5;
                p3_draw_field(old, 0); p3_draw_field(p3_focus, 1);
            } else if (c == '\r' || c == '\n') {
                g_user_config.year   = p3_vals[0];
                g_user_config.month  = p3_vals[1];
                g_user_config.day    = p3_vals[2];
                g_user_config.hour   = p3_vals[3];
                g_user_config.minute = p3_vals[4];
                return 1;
            } else if (c == '+' || c == 'k') {
                if (p3_vals[p3_focus] < p3_max[p3_focus]) p3_vals[p3_focus]++;
                p3_draw_field(p3_focus, 1);
            } else if (c == '-' || c == 'j') {
                if (p3_vals[p3_focus] > p3_min[p3_focus]) p3_vals[p3_focus]--;
                p3_draw_field(p3_focus, 1);
            }
        }

        wz_pause();
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Page 4 — Done
 * ══════════════════════════════════════════════════════════════════════════ */
static int page_done(void) {
    draw_panel_frame();
    draw_progress_dots(4);

    int cx  = g_px + PANEL_W / 2;
    int ty  = g_py + PANEL_HDR_H + 26;

    /* ── Green check circle ── */
    int ok_x = cx;
    int ok_y = ty + 46;
    gfx_fill_ellipse(ok_x, ok_y, 28, 28, W_GREEN_DIM);
    gfx_draw_ellipse(ok_x, ok_y, 28, 28, W_GREEN);
    gfx_draw_ellipse(ok_x, ok_y, 27, 27, 0x007A4A);

    /* Checkmark: short arm + long arm (2px thick each) */
    for (int t = 0; t < 2; t++) {
        /* Short arm: lower-left */
        for (int i = 0; i < 8; i++)
            gfx_fill_rect(ok_x - 10 + i + t, ok_y + 6 - i, 1, 2, W_GREEN);
        /* Long arm: upper-right */
        for (int i = 0; i < 16; i++)
            gfx_fill_rect(ok_x - 3 + i + t, ok_y + 6 - i, 1, 2, W_GREEN);
    }

    /* ── "All set!" title ── */
    const char *done_t = "All set!";
    int dw = wz_str_scaled_w(done_t, 2);
    ty += 92;
    wz_draw_str_scaled(cx - dw / 2, ty, done_t, W_GREEN, W_PANEL_BG, 2);

    /* ── Summary lines ── */
    ty += 28;

    char line[128];

    /* Welcome, <username>! */
    line[0] = '\0';
    wz_strcat(line, "Welcome, ");
    wz_strcat(line, g_user_config.username);
    wz_strcat(line, "!");
    fb_draw_str_at(cx - wz_slen(line) * 9 / 2, ty, line, W_TEXT, W_PANEL_BG);
    ty += 16;

    /* Keyboard */
    line[0] = '\0';
    wz_strcat(line, "Keyboard: ");
    wz_strcat(line, g_user_config.kbd_layout);
    fb_draw_str_at(cx - wz_slen(line) * 9 / 2, ty, line, W_TEXT_MUTED, W_PANEL_BG);
    ty += 16;

    /* Date/Time */
    char ybuf[8], mbuf[4], dbuf[4], hbuf[4], minbuf[4];
    wz_itoa(g_user_config.year, ybuf);
    wz_itoa2(g_user_config.month,  mbuf);
    wz_itoa2(g_user_config.day,    dbuf);
    wz_itoa2(g_user_config.hour,   hbuf);
    wz_itoa2(g_user_config.minute, minbuf);
    line[0] = '\0';
    wz_strcat(line, ybuf); wz_strcat(line, "-");
    wz_strcat(line, mbuf); wz_strcat(line, "-");
    wz_strcat(line, dbuf); wz_strcat(line, "  ");
    wz_strcat(line, hbuf); wz_strcat(line, ":");
    wz_strcat(line, minbuf);
    fb_draw_str_at(cx - wz_slen(line) * 9 / 2, ty, line, W_TEXT_MUTED, W_PANEL_BG);
    ty += 22;

    fb_draw_str_at(cx - wz_slen("OcarinaOs is ready to use.") * 9 / 2,
                   ty, "OcarinaOs is ready to use.", W_TEXT_HINT, W_PANEL_BG);

    /* ── Start button ── */
    wz_btn_t btn = { cx - 96, g_py + PANEL_H - 58, 192, 32, "Start OcarinaOs", 1 };
    draw_wz_btn(&btn, 0, 0);

    int prev_btn = 0, hov = 0;
    int lmx = mouse_get_x(), lmy = mouse_get_y();

    for (;;) {
        update_cursor(&lmx, &lmy);
        int mx = mouse_get_x(), my = mouse_get_y();

        int new_hov = btn_hit(&btn, mx, my);
        if (new_hov != hov) { hov = new_hov; draw_wz_btn(&btn, hov, 0); }

        if (mouse_press_edge(&prev_btn) && hov) {
            draw_wz_btn(&btn, 1, 1); wz_pause();
            g_user_config.completed = 1;
            return 1;
        }

        int c = kbd_poll();
        if (c == '\r' || c == '\n') { g_user_config.completed = 1; return 1; }

        wz_pause();
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * Entry point
 * ══════════════════════════════════════════════════════════════════════════ */
void setup_wizard_run(void) {
    g_sw = (int)fb_get_width();
    g_sh = (int)fb_get_height();
    g_px = (g_sw - PANEL_W) / 2;
    g_py = (g_sh - PANEL_H) / 2;

    serial_puts("[Wizard] First-run setup started.\n");

    /* Page order — Back returns to previous page */
    int page = 0;
    while (page < NUM_PAGES) {
        int dir = 0;
        switch (page) {
            case 0: dir = page_welcome();   break;
            case 1: dir = page_username();  break;
            case 2: dir = page_keyboard();  break;
            case 3: dir = page_datetime();  break;
            case 4: dir = page_done();      break;
            default: dir = 1;              break;
        }
        if (dir > 0)        page++;
        else if (page > 0)  page--;
    }

    serial_puts("[Wizard] Done. User=");
    serial_puts(g_user_config.username);
    serial_puts("  Layout=");
    serial_puts(g_user_config.kbd_layout);
    serial_puts("\n");
}
