#include "terminal.h"
#include "fb.h"          /* -Ihal  */
#include "gfx.h"
#include "wm/wm.h"       /* -Ikernel */
#include <stdint.h>

/* ── Constants ──────────────────────────────────────────────────────── */
#define TERM_BG  0x0D1117   /* dark near-black background */
#define TERM_FG  0xE6EDF3   /* near-white default text     */

#define CW  9    /* FB_CHAR_W  */
#define CH  9    /* FB_CHAR_H  */
#define TH  18   /* WM_TITLE_H */

/* ── State ──────────────────────────────────────────────────────────── */
static struct {
    int      win_id;
    int      wx, wy;                      /* cached window origin       */
    char     buf  [TERM_ROWS][TERM_COLS]; /* character buffer           */
    uint32_t fgbuf[TERM_ROWS][TERM_COLS]; /* per-char foreground colour */
    int      col, row;                    /* cursor position            */
    uint32_t cur_fg;
} T;

/* ── Helpers ─────────────────────────────────────────────────────────── */

static inline int cpx(int c) { return T.wx + TERM_PAD + c * CW; }
static inline int cpy(int r) { return T.wy + TH + TERM_PAD + r * CH; }

static void draw_cell(int col, int row) {
    char c = T.buf[row][col];
    uint32_t fg = T.fgbuf[row][col];
    fb_draw_char_at(cpx(col), cpy(row),
                    c ? c : ' ',
                    fg ? fg : TERM_FG,
                    TERM_BG);
}

static void draw_all(void) {
    for (int r = 0; r < TERM_ROWS; r++)
        for (int c = 0; c < TERM_COLS; c++)
            draw_cell(c, r);
}

static void fill_client(void) {
    gfx_fill_rect(T.wx + 1, T.wy + TH + 1,
                  TERM_WIN_W - 2, TERM_WIN_H - TH - 2, TERM_BG);
}

static void scroll_up(void) {
    for (int r = 0; r < TERM_ROWS - 1; r++) {
        for (int c = 0; c < TERM_COLS; c++) {
            T.buf  [r][c] = T.buf  [r+1][c];
            T.fgbuf[r][c] = T.fgbuf[r+1][c];
        }
    }
    for (int c = 0; c < TERM_COLS; c++) {
        T.buf  [TERM_ROWS-1][c] = 0;
        T.fgbuf[TERM_ROWS-1][c] = 0;
    }
    T.row = TERM_ROWS - 1;
    fill_client();
    draw_all();
}

/* on_draw callback – called by WM after drawing the window chrome.
 * Updates cached position (important after dragging), repaints content. */
static void term_on_draw(void *ud) {
    (void)ud;
    window_t *w = wm_get(T.win_id);
    if (w) { T.wx = w->x; T.wy = w->y; }
    fill_client();
    draw_all();
}

/* ── Public API ──────────────────────────────────────────────────────── */

void term_init(int x, int y) {
    for (int r = 0; r < TERM_ROWS; r++)
        for (int c = 0; c < TERM_COLS; c++) {
            T.buf  [r][c] = 0;
            T.fgbuf[r][c] = 0;
        }
    T.col    = 0;
    T.row    = 0;
    T.cur_fg = TERM_FG;

    T.win_id = wm_open("Terminal", x, y, TERM_WIN_W, TERM_WIN_H);
    window_t *w = wm_get(T.win_id);
    if (w) {
        w->on_draw  = term_on_draw;
        w->userdata = (void*)0;
        T.wx = w->x;
        T.wy = w->y;
    }
    fill_client();
}

void term_color(uint32_t fg, uint32_t bg) {
    (void)bg;          /* terminal always uses its own bg */
    T.cur_fg = fg;
}

void term_putc(char c) {
    /* Form-feed = clear (sent by fb_clear() when hook is active) */
    if (c == '\f') {
        for (int r = 0; r < TERM_ROWS; r++)
            for (int col = 0; col < TERM_COLS; col++) {
                T.buf  [r][col] = 0;
                T.fgbuf[r][col] = 0;
            }
        T.col = 0; T.row = 0;
        fill_client();
        return;
    }

    if (c == '\r') { T.col = 0; return; }

    if (c == '\b') {
        if (T.col > 0) {
            T.col--;
            T.buf  [T.row][T.col] = 0;
            T.fgbuf[T.row][T.col] = 0;
            fb_draw_char_at(cpx(T.col), cpy(T.row), ' ', TERM_FG, TERM_BG);
        }
        return;
    }

    if (c == '\n') {
        /* Clear remainder of current line */
        for (int i = T.col; i < TERM_COLS; i++) {
            T.buf  [T.row][i] = 0;
            T.fgbuf[T.row][i] = 0;
        }
        T.col = 0;
        T.row++;
        if (T.row >= TERM_ROWS) scroll_up();
        return;
    }

    if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) return;

    T.buf  [T.row][T.col] = c;
    T.fgbuf[T.row][T.col] = T.cur_fg;
    draw_cell(T.col, T.row);

    T.col++;
    if (T.col >= TERM_COLS) {
        T.col = 0;
        T.row++;
        if (T.row >= TERM_ROWS) scroll_up();
    }
}
