/*
 * distribution/userspace/setup/setup_wizard_icons.c — Procedural 20×20 vector-style icons.
 *
 * Each icon is drawn at (origin_x, origin_y), 20×20 px, transparent background.
 * Designs are pixel-perfect outlines — no fill backgrounds, no bounding boxes.
 */
#include "setup_wizard.h"

/* Shorthand helpers (local to this file) */
static void px(int ox, int oy, int x, int y, uint32_t c) { wizard_draw_pixel(ox+x, oy+y, c); }
static void hr(int ox, int oy, int x, int y, int w, uint32_t c) { wizard_horizontal_line(ox+x, oy+y, w, c); }
static void vr(int ox, int oy, int x, int y, int h, uint32_t c) { wizard_vertical_line(ox+x, oy+y, h, c); }
static void fc(int ox, int oy, int cx, int cy, int r, uint32_t c) { wizard_fill_circle(ox+cx, oy+cy, r, c); }
static void rg(int ox, int oy, int cx, int cy, int r, int t, uint32_t c) { wizard_draw_ring(ox+cx, oy+cy, r, t, c); }
static void fr(int ox, int oy, int x, int y, int w, int h, uint32_t c) { wizard_fill_rect(ox+x, oy+y, w, h, c); }
static void rr(int ox, int oy, int x, int y, int w, int h, int rad, uint32_t c) { wizard_fill_rounded_rect(ox+x, oy+y, w, h, rad, c); }

/* ── ICON_WELCOME : abstract 6-petal star (OcarinaOs feel) ──────────────── */
static void draw_icon_welcome(int ox, int oy, uint32_t c)
{
    fc(ox,oy, 10,10, 5, c);         /* center disc */
    fc(ox,oy, 10, 2, 3, c);         /* top petal */
    fc(ox,oy, 10,18, 3, c);         /* bottom petal */
    fc(ox,oy,  3, 6, 3, c);         /* top-left */
    fc(ox,oy, 17, 6, 3, c);         /* top-right */
    fc(ox,oy,  3,14, 3, c);         /* bottom-left */
    fc(ox,oy, 17,14, 3, c);         /* bottom-right */
}

/* ── ICON_USER : head + shoulders silhouette ─────────────────────────────── */
static void draw_icon_user(int ox, int oy, uint32_t c)
{
    fc(ox,oy, 10, 6, 4, c);         /* head */
    /* shoulders arc: widen from center downward */
    for (int dy = 0; dy < 8; dy++) {
        int half_w = 2 + (dy * 5) / 7;
        if (half_w > 8) half_w = 8;
        hr(ox,oy, 10-half_w, 12+dy, half_w*2, c);
    }
}

/* ── ICON_KEYBOARD : keyboard outline + keys ────────────────────────────── */
static void draw_icon_keyboard(int ox, int oy, uint32_t c)
{
    rr(ox,oy, 1,5, 18,11, 2, c);   /* outer body */
    /* key cutouts (draw background color rectangles) */
    uint32_t bg = COLOR_SIDEBAR_BASE;
    for (int row = 0; row < 2; row++)
        for (int col = 0; col < 5; col++)
            fr(ox,oy, 3+col*3, 7+row*3, 2, 2, bg);
    fr(ox,oy, 4,13, 10,2, bg);     /* spacebar */
}

/* ── ICON_CLOCK : circle outline + clock hands ──────────────────────────── */
static void draw_icon_clock(int ox, int oy, uint32_t c)
{
    rg(ox,oy, 10,10, 8, 2, c);     /* clock face ring */
    /* hour hand: 12 o'clock */
    vr(ox,oy, 10, 4, 7, c);
    /* minute hand: 3 o'clock */
    hr(ox,oy, 10,10, 6, c);
    fc(ox,oy, 10,10, 2, c);        /* center knob */
    /* tick marks at 12/3/6/9 */
    fr(ox,oy, 9, 2, 2, 2, c);
    fr(ox,oy, 9,16, 2, 2, c);
    fr(ox,oy, 2, 9, 2, 2, c);
    fr(ox,oy,16, 9, 2, 2, c);
}

/* ── ICON_SOUND : speaker cone + sound waves ────────────────────────────── */
static void draw_icon_sound(int ox, int oy, uint32_t c)
{
    /* speaker body */
    fr(ox,oy, 2,7, 5,6, c);
    /* cone (triangle expanding right) */
    for (int i = 0; i < 6; i++) {
        for (int xi = 6; xi < 6+i+1; xi++) {
            px(ox,oy, xi, 4+i, c);
            px(ox,oy, xi,15-i, c);
        }
    }
    /* sound wave arcs */
    rg(ox,oy, 12,10, 4, 1, c);
    rg(ox,oy, 12,10, 7, 1, c);
}

/* ── ICON_CHECKMARK : bold check stroke ─────────────────────────────────── */
static void draw_icon_checkmark(int ox, int oy, uint32_t c)
{
    /* short leg: bottom-left diagonal */
    for (int i = 0; i < 5; i++) {
        fr(ox,oy, 3+i,10+i, 2,2, c);
    }
    /* long leg: top-right diagonal */
    for (int i = 0; i < 9; i++) {
        fr(ox,oy, 7+i,14-i, 2,2, c);
    }
}

/* ── ICON_GLOBE : sphere with latitude/longitude lines ──────────────────── */
static void draw_icon_globe(int ox, int oy, uint32_t c)
{
    rg(ox,oy, 10,10, 8, 1, c);     /* outer ring */
    hr(ox,oy,  2,10,16, c);        /* equator */
    hr(ox,oy,  4, 6,12, c);        /* latitude 30°N */
    hr(ox,oy,  4,14,12, c);        /* latitude 30°S */
    vr(ox,oy, 10, 2,16, c);        /* prime meridian */
    /* two meridian arcs (simplified as tilted lines) */
    for (int i = 0; i < 7; i++) {
        px(ox,oy, 5+i, 3+i, c);   /* left arc */
        px(ox,oy,14-i, 3+i, c);   /* right arc */
    }
}

/* ── ICON_DISK : hard drive with platter ────────────────────────────────── */
static void draw_icon_disk(int ox, int oy, uint32_t c)
{
    rr(ox,oy, 2,3, 16,14, 2, c);   /* drive housing */
    /* platter (ring) */
    uint32_t bg = COLOR_CONTENT_BG;
    fc(ox,oy, 10,12, 5, bg);
    rg(ox,oy, 10,12, 5, 1, c);
    fc(ox,oy, 10,12, 1, c);        /* spindle */
    fc(ox,oy, 15, 6, 1, COLOR_ACCENT); /* activity LED */
    hr(ox,oy, 4, 8, 8, c);         /* connector strip */
}

/* ── ICON_ARROW_UP / DOWN : compact chevron arrows ──────────────────────── */
static void draw_icon_arrow_up(int ox, int oy, uint32_t c)
{
    for (int i = 0; i < 8; i++) {
        hr(ox,oy, 10-i, 12-i, i*2, c);
    }
}

static void draw_icon_arrow_down(int ox, int oy, uint32_t c)
{
    for (int i = 0; i < 8; i++) {
        hr(ox,oy, 2+i, 4+i, (8-i)*2, c);
    }
}

/* ── ICON_CHEVRON : right-pointing > ────────────────────────────────────── */
static void draw_icon_chevron(int ox, int oy, uint32_t c)
{
    for (int i = 0; i < 7; i++) {
        px(ox,oy, 6+i, 3+i, c);
        px(ox,oy, 6+i,17-i, c);
        px(ox,oy, 7+i, 3+i, c);
        px(ox,oy, 7+i,17-i, c);
    }
}

/* ── ICON_WIFI : three arc waves (like WiFi symbol) ─────────────────────── */
static void draw_icon_wifi(int ox, int oy, uint32_t c)
{
    fc(ox,oy, 10,17, 2, c);            /* center dot */
    for (int i = 0; i < 3; i++) {
        int r = 4 + i * 4;
        /* Draw partial arc (top half) as 3 horizontal lines to simulate arcs */
        int arc_y = 16 - r;
        int arc_hw = r * 8 / 10;
        if (arc_y >= 0 && arc_hw > 0)
            hr(ox,oy, 10-arc_hw, arc_y, arc_hw*2, c);
        if (arc_y+1 >= 0 && arc_hw > 1)
            hr(ox,oy, 10-arc_hw+1, arc_y+1, (arc_hw-1)*2, c);
    }
}

/* ── ICON_BT : Bluetooth symbol (diamond with up/down lines) ────────────── */
static void draw_icon_bt(int ox, int oy, uint32_t c)
{
    /* Vertical stem */
    vr(ox,oy, 10, 2,16, c);
    /* Upper diamond */
    for (int i = 0; i < 5; i++) {
        px(ox,oy, 10+i,  2+i, c);
        px(ox,oy, 10+i,  2+i+1, c);
    }
    for (int i = 0; i < 5; i++) {
        px(ox,oy, 10+i, 11-i, c);
        px(ox,oy, 10+i, 11-i-1, c);
    }
    /* Lower diamond */
    for (int i = 0; i < 5; i++) {
        px(ox,oy, 10+i, 10+i, c);
        px(ox,oy, 10+i, 10+i+1, c);
    }
    for (int i = 0; i < 5; i++) {
        px(ox,oy, 10+i, 19-i, c);
        px(ox,oy, 10+i, 19-i-1, c);
    }
}

/* ── ICON_LAN : ethernet/network symbol ─────────────────────────────────── */
static void draw_icon_lan(int ox, int oy, uint32_t c)
{
    /* Three arcs stacked (like WiFi but symmetrical = LAN/signal) */
    fc(ox,oy, 10,14, 2, c);
    /* Arc 1 */
    hr(ox,oy, 7,11, 6, c); hr(ox,oy, 6,10, 8, c);
    /* Arc 2 */
    hr(ox,oy, 4, 7, 12, c); hr(ox,oy, 3, 6, 14, c);
    /* Arc 3 */
    hr(ox,oy, 1, 3, 18, c); hr(ox,oy, 0, 2, 20, c);
    /* Erase middle of arcs to make them look like arcs */
    uint32_t bg = COLOR_CONTENT_BG;
    fr(ox,oy, 2,4, 16,4, bg);   /* gap between arcs 2 and 3 */
    fr(ox,oy, 5,8, 10,1, bg);   /* gap between arcs 1 and 2 */
}

/* ── ICON_VOLUME : speaker + waves ──────────────────────────────────────── */
static void draw_icon_volume(int ox, int oy, uint32_t c)
{
    /* Speaker body */
    fr(ox,oy, 1,6, 5,8, c);
    /* Cone */
    for (int i = 0; i < 7; i++) {
        hr(ox,oy, 6+i, 5-i/2, (i/2+1)*2, c);
        hr(ox,oy, 6+i, 14+i/2-(i/2+1)*2+1, (i/2+1)*2, c);
    }
    /* Waves */
    rg(ox,oy, 13,10, 3, 1, c);
    rg(ox,oy, 13,10, 6, 1, c);
}

/* ── ICON_BELL : notification bell shape ────────────────────────────────── */
static void draw_icon_bell(int ox, int oy, uint32_t c)
{
    /* Bell dome */
    fc(ox,oy, 10, 9, 6, c);
    /* Bell sides */
    fr(ox,oy, 4,9, 12,6, c);
    /* Clapper */
    fc(ox,oy, 10,16, 3, c);
    /* Top knob */
    fr(ox,oy, 9,2, 2,3, c);
    /* Erase dome top to make bell shape */
    uint32_t bg = COLOR_SIDEBAR_BASE;
    for (int i = 0; i < 4; i++)
        hr(ox,oy, 4+i, 3+i, 12-i*2, bg);
}

/* ── ICON_MIC : microphone capsule + stand ──────────────────────────────── */
static void draw_icon_mic(int ox, int oy, uint32_t c)
{
    /* Capsule */
    rr(ox,oy, 7,1, 6,10, 3, c);
    /* Stand arch */
    rg(ox,oy, 10,12, 5, 2, c);
    /* Remove bottom half of ring (keep only arc) */
    fr(ox,oy, 5,12, 10,6, COLOR_SIDEBAR_BASE);
    rg(ox,oy, 10,12, 5, 2, c);
    fr(ox,oy, 5,13, 10,5, COLOR_SIDEBAR_BASE);
    /* Stem */
    vr(ox,oy, 10,15, 4, c);
    /* Base */
    hr(ox,oy, 7,18, 6, c);
    hr(ox,oy, 7,19, 6, c);
}

/* ── Dispatcher ─────────────────────────────────────────────────────────── */
void wizard_draw_icon(int x, int y, int icon_id, uint32_t color)
{
    switch (icon_id) {
    case WIZARD_ICON_WELCOME:    draw_icon_welcome(x, y, color);    break;
    case WIZARD_ICON_USER:       draw_icon_user(x, y, color);       break;
    case WIZARD_ICON_KEYBOARD:   draw_icon_keyboard(x, y, color);   break;
    case WIZARD_ICON_CLOCK:      draw_icon_clock(x, y, color);      break;
    case WIZARD_ICON_SOUND:      draw_icon_sound(x, y, color);      break;
    case WIZARD_ICON_CHECKMARK:  draw_icon_checkmark(x, y, color);  break;
    case WIZARD_ICON_GLOBE:      draw_icon_globe(x, y, color);      break;
    case WIZARD_ICON_DISK:       draw_icon_disk(x, y, color);       break;
    case WIZARD_ICON_ARROW_UP:   draw_icon_arrow_up(x, y, color);   break;
    case WIZARD_ICON_ARROW_DOWN: draw_icon_arrow_down(x, y, color); break;
    case WIZARD_ICON_CHEVRON:    draw_icon_chevron(x, y, color);    break;
    case WIZARD_ICON_WIFI:       draw_icon_wifi(x, y, color);       break;
    case WIZARD_ICON_BT:         draw_icon_bt(x, y, color);         break;
    case WIZARD_ICON_LAN:        draw_icon_lan(x, y, color);        break;
    case WIZARD_ICON_VOLUME:     draw_icon_volume(x, y, color);     break;
    case WIZARD_ICON_BELL:       draw_icon_bell(x, y, color);       break;
    case WIZARD_ICON_MIC:        draw_icon_mic(x, y, color);        break;
    }
}
