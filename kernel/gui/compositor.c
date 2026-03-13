/*
 * compositor.c — OcarinaOs Canvas Compositor  (Phase 14)
 *
 * Blits per-window canvases onto the linear framebuffer in WM z-order.
 * Only dirty canvases are redrawn each frame (dirty flag system).
 */
#include "compositor.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include "../../hal/mouse.h"
#include "../../kernel/wm/wm.h"

/* ── Canvas registry ─────────────────────────────────────────────────────── */
#define COMP_MAX_CANVASES  WM_MAX_WINDOWS

typedef struct {
    int       win_id;
    canvas_t *canvas;
} canvas_entry_t;

static canvas_entry_t g_canvases[COMP_MAX_CANVASES];
static int            g_n_canvases = 0;

/* Whether the desktop background needs a full repaint */
static int g_invalidated = 1;

/* Desktop background colour — keep in sync with desktop.c */
#define COMP_DESKTOP_BG  0x0D1117
#define COMP_DOT_COL     0x131C27
#define COMP_DOT_STEP    24

/* ── Init ────────────────────────────────────────────────────────────────── */
void compositor_init(void) {
    for (int i = 0; i < COMP_MAX_CANVASES; i++) {
        g_canvases[i].win_id = -1;
        g_canvases[i].canvas = (canvas_t *)0;
    }
    g_n_canvases  = 0;
    g_invalidated = 1;
}

/* ── Registry ────────────────────────────────────────────────────────────── */
int compositor_register_canvas(int win_id, canvas_t *canvas) {
    /* Update if already registered */
    for (int i = 0; i < COMP_MAX_CANVASES; i++) {
        if (g_canvases[i].win_id == win_id) {
            g_canvases[i].canvas = canvas;
            return 0;
        }
    }
    /* New entry */
    for (int i = 0; i < COMP_MAX_CANVASES; i++) {
        if (g_canvases[i].win_id < 0) {
            g_canvases[i].win_id = win_id;
            g_canvases[i].canvas = canvas;
            g_n_canvases++;
            return 0;
        }
    }
    return -1; /* full */
}

void compositor_unregister_canvas(int win_id) {
    for (int i = 0; i < COMP_MAX_CANVASES; i++) {
        if (g_canvases[i].win_id == win_id) {
            g_canvases[i].win_id = -1;
            g_canvases[i].canvas = (canvas_t *)0;
            g_n_canvases--;
            g_invalidated = 1;
            return;
        }
    }
}

canvas_t *compositor_get_canvas(int win_id) {
    for (int i = 0; i < COMP_MAX_CANVASES; i++)
        if (g_canvases[i].win_id == win_id)
            return g_canvases[i].canvas;
    return (canvas_t *)0;
}

void compositor_invalidate(void) { g_invalidated = 1; }

/* ── Fast pixel blit: canvas → framebuffer ───────────────────────────────── */
static void blit_canvas(canvas_t *c, int dst_x, int dst_y) {
    if (!c || !c->pixels) return;

    uint8_t  *fb_base  = fb_get_base();
    uint64_t  fb_pitch = fb_get_pitch();
    int       fb_w     = (int)fb_get_width();
    int       fb_h     = (int)fb_get_height();

    for (int row = 0; row < c->h; row++) {
        int fy = dst_y + row;
        if (fy < 0 || fy >= fb_h) continue;

        uint32_t *dst_row = (uint32_t *)(fb_base + (uint64_t)fy * fb_pitch);
        uint32_t *src_row = c->pixels + row * c->w;

        for (int col = 0; col < c->w; col++) {
            int fx = dst_x + col;
            if (fx < 0 || fx >= fb_w) continue;
            dst_row[fx] = src_row[col];
        }
    }
    canvas_clear_dirty(c);
}

/* ── Repaint desktop background (fast path: only dirty regions) ──────────── */
static void repaint_background(void) {
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    gfx_fill_rect(0, 0, sw, sh, COMP_DESKTOP_BG);
    for (int y = 0; y < sh; y += COMP_DOT_STEP)
        for (int x = 0; x < sw; x += COMP_DOT_STEP)
            gfx_fill_rect(x, y, 1, 1, COMP_DOT_COL);
}

/* ── compositor_tick ─────────────────────────────────────────────────────── */
void compositor_tick(void) {
    /* Check if any canvas is dirty */
    int any_dirty = g_invalidated;
    if (!any_dirty) {
        for (int i = 0; i < COMP_MAX_CANVASES; i++) {
            if (g_canvases[i].win_id >= 0 &&
                g_canvases[i].canvas &&
                g_canvases[i].canvas->dirty) {
                any_dirty = 1;
                break;
            }
        }
    }
    if (!any_dirty) return;  /* nothing to do this frame */

    /* Full background repaint if invalidated (window moved/closed) */
    if (g_invalidated) {
        repaint_background();
        g_invalidated = 0;
        /* Mark ALL canvases dirty so they get redrawn over the fresh bg */
        for (int i = 0; i < COMP_MAX_CANVASES; i++)
            if (g_canvases[i].win_id >= 0 && g_canvases[i].canvas)
                canvas_mark_dirty(g_canvases[i].canvas);
    }

    /*
     * Walk the WM z-stack bottom → top.
     * For each window, ask the WM for its position and blit the canvas there.
     * The WM still draws the window chrome (title bar, buttons) directly to
     * the framebuffer via its existing draw_window() path.  The canvas covers
     * only the client area inside the chrome.
     */
    for (int z = 0; z < WM_MAX_WINDOWS; z++) {
        /* wm_get_by_index iterates slots, not z-order — we use wm_get per id.
         * The WM exposes wm_get_by_index(slot) which gives us all windows;
         * we rely on wm_redraw_all() for chrome and only blit client content. */
        window_t *w = wm_get_by_index(z);
        if (!w || !w->visible) continue;

        canvas_t *c = compositor_get_canvas(w->id);
        if (!c || !c->dirty) continue;

        /* Client area origin: inside the border + title bar */
        int client_x = w->x + 2;
        int client_y = w->y + WM_TITLE_H + 1;

        blit_canvas(c, client_x, client_y);
    }

    /* Redraw chrome on top of blitted canvases (ensures title bars correct) */
    wm_redraw_all();

    /* Restore cursor on top of everything */
    gfx_cursor_show();
}
