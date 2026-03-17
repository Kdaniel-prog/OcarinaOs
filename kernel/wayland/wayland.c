/*
 * kernel/wayland/wayland.c — In-kernel Wayland protocol server
 *
 * Implements the Wayland wire protocol on top of our AF_UNIX sockets.
 * Brave/Chromium Ozone-Wayland connects here and renders via wl_shm.
 *
 * Wire protocol:
 *   Each message: [object_id u32][opcode u16 | size u16][args...]
 *   Strings:      [len u32][bytes...][padding to 4]
 *   File descriptors: out-of-band via SCM_RIGHTS (stored in unix_sock pending_fds)
 */
#include "wayland.h"
#include "../linux/unix_socket.h"
#include "../../hal/platform/serial.h"
#include "../../hal/display/fb.h"
#include "../../hal/display/gfx.h"
#include "../../hal/input/kbd.h"
#include "../../hal/input/mouse.h"
#include "../../kernel/mm/heap.h"
#include <stdint.h>
#include <stddef.h>

/* ── Linux evdev button codes ─────────────────────────────────────────────── */
#define BTN_LEFT    0x110
#define BTN_RIGHT   0x111
#define BTN_MIDDLE  0x112

/* Wayland wl_pointer::button state */
#define WL_POINTER_BUTTON_STATE_RELEASED 0
#define WL_POINTER_BUTTON_STATE_PRESSED  1

/* Wayland wl_keyboard::key state */
#define WL_KEYBOARD_KEY_STATE_RELEASED 0
#define WL_KEYBOARD_KEY_STATE_PRESSED  1

/* Wayland wl_keyboard::keymap format */
#define WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP 0
#define WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1    1

/* Wayland wl_seat::capability bitmask */
#define WL_SEAT_CAP_POINTER  (1u)
#define WL_SEAT_CAP_KEYBOARD (2u)

/* ── Limits ─────────────────────────────────────────────────────────────── */
#define WL_MAX_CLIENTS  8
#define WL_MAX_OBJECTS  256
#define WL_TX_BUF       8192
#define WL_RX_BUF       8192

/* ── Wayland global names ─────────────────────────────────────────────── */
#define WL_GLOBAL_COMPOSITOR  1u
#define WL_GLOBAL_SHM         2u
#define WL_GLOBAL_XDG         3u
#define WL_GLOBAL_OUTPUT      4u
#define WL_GLOBAL_SEAT        5u

/* ── wl_shm pixel formats ─────────────────────────────────────────────── */
#define WL_SHM_FORMAT_ARGB8888  0u
#define WL_SHM_FORMAT_XRGB8888  1u

/* ── Object types ─────────────────────────────────────────────────────── */
typedef enum {
    OBJ_NONE=0, OBJ_DISPLAY, OBJ_REGISTRY, OBJ_COMPOSITOR,
    OBJ_SURFACE, OBJ_SHM, OBJ_SHM_POOL, OBJ_BUFFER,
    OBJ_CALLBACK, OBJ_OUTPUT, OBJ_SEAT, OBJ_POINTER, OBJ_KEYBOARD,
    OBJ_XDG_WM_BASE, OBJ_XDG_SURFACE, OBJ_XDG_TOPLEVEL, OBJ_REGION,
} obj_type_t;

/* ── Surface state ────────────────────────────────────────────────────── */
typedef struct {
    uint8_t  *data;            /* pixel buffer (kernel virtual) */
    int32_t   width, height;
    int32_t   stride;
    uint32_t  format;
    int       busy;
} wl_buf_t;

typedef struct {
    uint8_t  *data;            /* shared memory base (kernel virtual) */
    uint32_t  size;
} wl_pool_t;

typedef struct {
    uint32_t  id;              /* wl_surface object id */
    uint32_t  xdg_surface_id;
    uint32_t  xdg_toplevel_id;
    wl_buf_t *pending;         /* attached but not committed */
    wl_buf_t *current;         /* last committed */
    int32_t   x, y;
    int32_t   w, h;
    char      title[64];
    uint32_t  frame_cb_id;    /* 0=none */
    int       configured;
} wl_surface_t;

/* ── Object entry ─────────────────────────────────────────────────────── */
typedef struct {
    obj_type_t type;
    uint32_t   id;
    void      *data;   /* wl_surface_t* / wl_buf_t* / wl_pool_t* / NULL */
} wl_obj_t;

/* ── Client ───────────────────────────────────────────────────────────── */
typedef struct {
    int          active;
    unix_sock_t *peer;          /* server-side peer: read from here, write to peer->peer */

    wl_obj_t     objs[WL_MAX_OBJECTS];

    uint8_t      tx[WL_TX_BUF];
    uint32_t     tx_len;

    uint8_t      rx[WL_RX_BUF];
    uint32_t     rx_len;

    uint32_t     serial;

    /* Input device object IDs (0 = not created yet) */
    uint32_t     keyboard_id;
    uint32_t     pointer_id;

    /* Focused surface (0 = none) */
    uint32_t     focused_surface_id;

    /* Last known input state for delta detection */
    int32_t      last_mx, last_my;
    uint8_t      last_buttons;
} wl_client_t;

/* ── Global state ─────────────────────────────────────────────────────── */
static unix_sock_t *g_listen = (void*)0;
static wl_client_t  g_clients[WL_MAX_CLIENTS];

/* ─────────────────────────────────────────────────────────────────────── */
/*  Wire helpers                                                            */
/* ─────────────────────────────────────────────────────────────────────── */

static void tx_u32(wl_client_t *c, uint32_t v) {
    if (c->tx_len + 4 > WL_TX_BUF) return;
    c->tx[c->tx_len+0] = (uint8_t)(v);
    c->tx[c->tx_len+1] = (uint8_t)(v>>8);
    c->tx[c->tx_len+2] = (uint8_t)(v>>16);
    c->tx[c->tx_len+3] = (uint8_t)(v>>24);
    c->tx_len += 4;
}

/* Begin a message: returns offset of the size/opcode word for later patching */
static uint32_t tx_begin(wl_client_t *c, uint32_t obj_id, uint16_t opcode) {
    uint32_t hdr_off = c->tx_len;
    tx_u32(c, obj_id);
    tx_u32(c, (uint32_t)opcode);  /* placeholder; size filled in tx_end */
    return hdr_off;
}

static void tx_end(wl_client_t *c, uint32_t hdr_off) {
    uint32_t size = c->tx_len - hdr_off;
    /* patch size into bytes [4..5] of the header (little-endian) */
    c->tx[hdr_off+4] = (uint8_t)(size);
    c->tx[hdr_off+5] = (uint8_t)(size>>8);
}

static void tx_str(wl_client_t *c, const char *s) {
    uint32_t len = 0;
    while (s[len]) len++;
    len++;  /* include NUL */
    tx_u32(c, len);
    for (uint32_t i = 0; i < len; i++) {
        if (c->tx_len < WL_TX_BUF) c->tx[c->tx_len++] = (uint8_t)s[i];
    }
    /* pad to 4 bytes */
    while (c->tx_len & 3) {
        if (c->tx_len < WL_TX_BUF) c->tx[c->tx_len++] = 0;
    }
}

/* Flush TX buffer to client's socket */
static void tx_flush(wl_client_t *c) {
    if (!c->tx_len || !c->peer || !c->peer->peer) return;
    unix_rx_push(c->peer->peer, c->tx, c->tx_len);
    c->tx_len = 0;
}

/* Read u32 from RX buffer at offset, advance offset */
static uint32_t rx_u32(const uint8_t *buf, uint32_t *off) {
    uint32_t v = (uint32_t)buf[*off]
               | ((uint32_t)buf[*off+1]<<8)
               | ((uint32_t)buf[*off+2]<<16)
               | ((uint32_t)buf[*off+3]<<24);
    *off += 4;
    return v;
}

/* Read a Wayland string at offset, copy to dst (max dstlen bytes) */
static void rx_str(const uint8_t *buf, uint32_t *off, char *dst, uint32_t dstlen) {
    uint32_t len = rx_u32(buf, off);
    uint32_t pad = (4 - (len & 3)) & 3;
    for (uint32_t i = 0; i < len && i < dstlen-1; i++) dst[i] = (char)buf[(*off)+i];
    dst[len < dstlen ? len : dstlen-1] = '\0';
    *off += len + pad;
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Object registry                                                         */
/* ─────────────────────────────────────────────────────────────────────── */

static wl_obj_t *obj_find(wl_client_t *c, uint32_t id) {
    if (id == 0) return (void*)0;
    for (int i = 0; i < WL_MAX_OBJECTS; i++)
        if (c->objs[i].type != OBJ_NONE && c->objs[i].id == id)
            return &c->objs[i];
    return (void*)0;
}

static wl_obj_t *obj_alloc(wl_client_t *c, uint32_t id, obj_type_t type, void *data) {
    for (int i = 0; i < WL_MAX_OBJECTS; i++) {
        if (c->objs[i].type == OBJ_NONE) {
            c->objs[i].type = type;
            c->objs[i].id   = id;
            c->objs[i].data = data;
            return &c->objs[i];
        }
    }
    return (void*)0;
}

static void obj_free(wl_client_t *c, uint32_t id) {
    for (int i = 0; i < WL_MAX_OBJECTS; i++) {
        if (c->objs[i].id == id && c->objs[i].type != OBJ_NONE) {
            if (c->objs[i].data) kfree(c->objs[i].data);
            c->objs[i].type = OBJ_NONE;
            c->objs[i].id   = 0;
            c->objs[i].data = (void*)0;
            return;
        }
    }
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Events                                                                  */
/* ─────────────────────────────────────────────────────────────────────── */

/* wl_registry::global(name, interface, version) */
static void evt_global(wl_client_t *c, uint32_t reg_id,
                        uint32_t name, const char *iface, uint32_t ver) {
    uint32_t h = tx_begin(c, reg_id, 0);
    tx_u32(c, name);
    tx_str(c, iface);
    tx_u32(c, ver);
    tx_end(c, h);
}

/* wl_display::delete_id(id) */
static void evt_delete_id(wl_client_t *c, uint32_t id) {
    uint32_t h = tx_begin(c, 1, 1);
    tx_u32(c, id);
    tx_end(c, h);
}

/* wl_callback::done(serial) */
static void evt_callback_done(wl_client_t *c, uint32_t cb_id, uint32_t serial) {
    uint32_t h = tx_begin(c, cb_id, 0);
    tx_u32(c, serial);
    tx_end(c, h);
    evt_delete_id(c, cb_id);
}

/* wl_shm::format(format) */
static void evt_shm_format(wl_client_t *c, uint32_t shm_id, uint32_t fmt) {
    uint32_t h = tx_begin(c, shm_id, 0);
    tx_u32(c, fmt);
    tx_end(c, h);
}

/* xdg_wm_base::ping(serial) */
static void evt_ping(wl_client_t *c, uint32_t xdg_id) {
    uint32_t s = ++c->serial;
    uint32_t h = tx_begin(c, xdg_id, 0);
    tx_u32(c, s);
    tx_end(c, h);
}

/* xdg_surface::configure(serial) */
static void evt_xdg_surface_configure(wl_client_t *c, uint32_t xdg_surf_id) {
    uint32_t s = ++c->serial;
    uint32_t h = tx_begin(c, xdg_surf_id, 0);
    tx_u32(c, s);
    tx_end(c, h);
}

/* xdg_toplevel::configure(width, height, states[]) */
static void evt_xdg_toplevel_configure(wl_client_t *c, uint32_t tl_id,
                                        int32_t w, int32_t h) {
    /* states array: wl_array with 0 elements (no active state flags for now) */
    uint32_t hdr = tx_begin(c, tl_id, 0);
    tx_u32(c, (uint32_t)w);
    tx_u32(c, (uint32_t)h);
    tx_u32(c, 0);  /* states array length = 0 */
    tx_end(c, hdr);
}

/* wl_surface::enter(output) */
static void __attribute__((unused)) evt_surface_enter(wl_client_t *c, uint32_t surf_id, uint32_t output_id) {
    uint32_t h = tx_begin(c, surf_id, 0);
    tx_u32(c, output_id);
    tx_end(c, h);
}

/* wl_output::geometry + mode + done (initial output advertisement) */
static void evt_output_info(wl_client_t *c, uint32_t out_id) {
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    /* geometry */
    {
        uint32_t h = tx_begin(c, out_id, 0); /* opcode 0=geometry */
        tx_u32(c, 0); tx_u32(c, 0);          /* x, y */
        tx_u32(c, (uint32_t)(sw * 25 / 96)); /* phys_width_mm */
        tx_u32(c, (uint32_t)(sh * 25 / 96)); /* phys_height_mm */
        tx_u32(c, 0);                         /* subpixel: unknown */
        tx_str(c, "OcarinaOs");               /* make */
        tx_str(c, "VirtualDisplay");          /* model */
        tx_u32(c, 0);                         /* transform: normal */
        tx_end(c, h);
    }
    /* mode */
    {
        uint32_t h = tx_begin(c, out_id, 1); /* opcode 1=mode */
        tx_u32(c, 3u);                        /* flags: current|preferred */
        tx_u32(c, (uint32_t)sw);
        tx_u32(c, (uint32_t)sh);
        tx_u32(c, 60000);                     /* refresh: 60 Hz in mHz */
        tx_end(c, h);
    }
    /* scale */
    {
        uint32_t h = tx_begin(c, out_id, 3); /* opcode 3=scale */
        tx_u32(c, 1);
        tx_end(c, h);
    }
    /* done */
    {
        uint32_t h = tx_begin(c, out_id, 2); /* opcode 2=done */
        tx_end(c, h);
    }
}

/* wl_buffer::release */
static void evt_buffer_release(wl_client_t *c, uint32_t buf_id) {
    uint32_t h = tx_begin(c, buf_id, 0);
    tx_end(c, h);
}

/* wl_seat::capabilities(caps) */
static void evt_seat_capabilities(wl_client_t *c, uint32_t seat_id, uint32_t caps) {
    uint32_t h = tx_begin(c, seat_id, 0);
    tx_u32(c, caps);
    tx_end(c, h);
}

/* wl_seat::name(name) */
static void evt_seat_name(wl_client_t *c, uint32_t seat_id, const char *name) {
    uint32_t h = tx_begin(c, seat_id, 1);
    tx_str(c, name);
    tx_end(c, h);
}

/* wl_keyboard::keymap(format, fd[SCM], size)
 * We send format=0 (no_keymap) so the client won't try to mmap the fd.
 * A 4-byte in-band placeholder is sent for the fd argument (protocol requires it). */
static void evt_keyboard_keymap(wl_client_t *c, uint32_t kbd_id) {
    uint32_t h = tx_begin(c, kbd_id, 0);
    tx_u32(c, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP); /* format */
    tx_u32(c, 0);                                    /* fd placeholder (no SCM_RIGHTS) */
    tx_u32(c, 0);                                    /* size = 0 */
    tx_end(c, h);
}

/* wl_keyboard::enter(serial, surface, keys[]) */
static void evt_keyboard_enter(wl_client_t *c, uint32_t kbd_id, uint32_t surf_id) {
    uint32_t h = tx_begin(c, kbd_id, 1);
    tx_u32(c, ++c->serial);
    tx_u32(c, surf_id);
    tx_u32(c, 0);  /* keys wl_array: size=0 (no currently pressed keys) */
    tx_end(c, h);
}

/* wl_keyboard::leave(serial, surface) */
static void __attribute__((unused)) evt_keyboard_leave(wl_client_t *c, uint32_t kbd_id, uint32_t surf_id) {
    uint32_t h = tx_begin(c, kbd_id, 2);
    tx_u32(c, ++c->serial);
    tx_u32(c, surf_id);
    tx_end(c, h);
}

/* wl_keyboard::key(serial, time, key, state)
 * key = Linux evdev keycode (which matches PS/2 scancode set 1 for basic keys) */
static void evt_keyboard_key(wl_client_t *c, uint32_t kbd_id,
                              uint32_t key, uint32_t state) {
    uint32_t h = tx_begin(c, kbd_id, 3);
    tx_u32(c, ++c->serial);
    tx_u32(c, 0);      /* time: 0 (ms) — real timer not critical */
    tx_u32(c, key);
    tx_u32(c, state);
    tx_end(c, h);
}

/* wl_keyboard::modifiers(serial, mods_dep, mods_lat, mods_lock, group) */
static void evt_keyboard_modifiers(wl_client_t *c, uint32_t kbd_id) {
    uint32_t mods = 0;
    if (kbd_shift_held()) mods |= (1u << 0);  /* shift */
    if (kbd_ctrl_held())  mods |= (1u << 2);  /* ctrl */
    uint32_t h = tx_begin(c, kbd_id, 4);
    tx_u32(c, ++c->serial);
    tx_u32(c, mods);   /* mods_depressed */
    tx_u32(c, 0);      /* mods_latched */
    tx_u32(c, 0);      /* mods_locked */
    tx_u32(c, 0);      /* group */
    tx_end(c, h);
}

/* wl_pointer::enter(serial, surface, sx_f, sy_f)  — fixed-point 24.8 */
static void evt_pointer_enter(wl_client_t *c, uint32_t ptr_id,
                               uint32_t surf_id, int32_t x, int32_t y) {
    uint32_t h = tx_begin(c, ptr_id, 0);
    tx_u32(c, ++c->serial);
    tx_u32(c, surf_id);
    tx_u32(c, (uint32_t)(x << 8));   /* wl_fixed: int * 256 */
    tx_u32(c, (uint32_t)(y << 8));
    tx_end(c, h);
}

/* wl_pointer::leave(serial, surface) */
static void __attribute__((unused)) evt_pointer_leave(wl_client_t *c, uint32_t ptr_id, uint32_t surf_id) {
    uint32_t h = tx_begin(c, ptr_id, 1);
    tx_u32(c, ++c->serial);
    tx_u32(c, surf_id);
    tx_end(c, h);
}

/* wl_pointer::motion(time, sx_f, sy_f) */
static void evt_pointer_motion(wl_client_t *c, uint32_t ptr_id,
                                int32_t x, int32_t y) {
    uint32_t h = tx_begin(c, ptr_id, 2);
    tx_u32(c, 0);                     /* time */
    tx_u32(c, (uint32_t)(x << 8));   /* wl_fixed */
    tx_u32(c, (uint32_t)(y << 8));
    tx_end(c, h);
}

/* wl_pointer::button(serial, time, button, state) */
static void evt_pointer_button(wl_client_t *c, uint32_t ptr_id,
                                uint32_t btn_code, uint32_t state) {
    uint32_t h = tx_begin(c, ptr_id, 3);
    tx_u32(c, ++c->serial);
    tx_u32(c, 0);        /* time */
    tx_u32(c, btn_code); /* BTN_LEFT / BTN_RIGHT / BTN_MIDDLE */
    tx_u32(c, state);
    tx_end(c, h);
}

/* wl_pointer::frame() — signals end of a logical event group */
static void evt_pointer_frame(wl_client_t *c, uint32_t ptr_id) {
    uint32_t h = tx_begin(c, ptr_id, 5);
    tx_end(c, h);
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Surface compositing                                                      */
/* ─────────────────────────────────────────────────────────────────────── */

static void composite_surface(wl_surface_t *surf) {
    wl_buf_t *buf = surf->current;
    if (!buf || !buf->data) return;

    int fw = (int)fb_get_width();
    int fh = (int)fb_get_height();
    uint8_t *fb = fb_get_base();
    uint32_t pitch = (uint32_t)fb_get_pitch();
    if (!fb) return;

    int w = buf->width, h = buf->height;
    int sx = surf->x, sy = surf->y;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;

    for (int y = 0; y < h && (sy + y) < fh; y++) {
        for (int x = 0; x < w && (sx + x) < fw; x++) {
            int src_off = y * buf->stride + x * 4;
            uint8_t b = buf->data[src_off+0];
            uint8_t g = buf->data[src_off+1];
            uint8_t r = buf->data[src_off+2];
            uint8_t a = buf->data[src_off+3];

            uint32_t dst_off = (uint32_t)(sy + y) * pitch + (uint32_t)(sx + x) * 4;
            if (a == 255) {
                fb[dst_off+0] = b;
                fb[dst_off+1] = g;
                fb[dst_off+2] = r;
                fb[dst_off+3] = 0xFF;
            } else if (a > 0) {
                /* Alpha blend */
                uint32_t ia = 255 - a;
                fb[dst_off+0] = (uint8_t)((b * a + fb[dst_off+0] * ia) >> 8);
                fb[dst_off+1] = (uint8_t)((g * a + fb[dst_off+1] * ia) >> 8);
                fb[dst_off+2] = (uint8_t)((r * a + fb[dst_off+2] * ia) >> 8);
                fb[dst_off+3] = 0xFF;
            }
        }
    }
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Request handlers                                                         */
/* ─────────────────────────────────────────────────────────────────────── */

static void handle_wl_display(wl_client_t *c, uint32_t id __attribute__((unused)),
                               uint16_t op, const uint8_t *args, uint32_t alen) {
    uint32_t off = 0;
    if (op == 0) {
        /* sync(callback_id) */
        if (alen < 4) return;
        uint32_t cb_id = rx_u32(args, &off);
        obj_alloc(c, cb_id, OBJ_CALLBACK, (void*)0);
        evt_callback_done(c, cb_id, ++c->serial);
    } else if (op == 1) {
        /* get_registry(registry_id) */
        if (alen < 4) return;
        uint32_t reg_id = rx_u32(args, &off);
        obj_alloc(c, reg_id, OBJ_REGISTRY, (void*)0);
        /* Advertise all globals */
        evt_global(c, reg_id, WL_GLOBAL_COMPOSITOR, "wl_compositor", 4);
        evt_global(c, reg_id, WL_GLOBAL_SHM,        "wl_shm",        1);
        evt_global(c, reg_id, WL_GLOBAL_XDG,        "xdg_wm_base",   2);
        evt_global(c, reg_id, WL_GLOBAL_OUTPUT,     "wl_output",     3);
        evt_global(c, reg_id, WL_GLOBAL_SEAT,       "wl_seat",       5);
    }
}

static void handle_wl_registry(wl_client_t *c, uint32_t id __attribute__((unused)),
                                 uint16_t op, const uint8_t *args, uint32_t alen) {
    if (op != 0 || alen < 16) return;  /* bind */
    uint32_t off = 0;
    uint32_t name    = rx_u32(args, &off);
    /* skip interface string */
    uint32_t slen = rx_u32(args, &off);
    uint32_t spad = (4 - (slen & 3)) & 3;
    off += slen + spad;
    /* skip version */
    rx_u32(args, &off);
    uint32_t new_id = rx_u32(args, &off);

    if (name == WL_GLOBAL_COMPOSITOR) {
        obj_alloc(c, new_id, OBJ_COMPOSITOR, (void*)0);
    } else if (name == WL_GLOBAL_SHM) {
        obj_alloc(c, new_id, OBJ_SHM, (void*)0);
        /* Announce supported pixel formats */
        evt_shm_format(c, new_id, WL_SHM_FORMAT_ARGB8888);
        evt_shm_format(c, new_id, WL_SHM_FORMAT_XRGB8888);
    } else if (name == WL_GLOBAL_XDG) {
        obj_alloc(c, new_id, OBJ_XDG_WM_BASE, (void*)0);
        evt_ping(c, new_id);
    } else if (name == WL_GLOBAL_OUTPUT) {
        obj_alloc(c, new_id, OBJ_OUTPUT, (void*)0);
        evt_output_info(c, new_id);
    } else if (name == WL_GLOBAL_SEAT) {
        obj_alloc(c, new_id, OBJ_SEAT, (void*)0);
        evt_seat_capabilities(c, new_id,
                              WL_SEAT_CAP_POINTER | WL_SEAT_CAP_KEYBOARD);
        evt_seat_name(c, new_id, "default");
    }
}

static void handle_wl_compositor(wl_client_t *c, uint32_t id __attribute__((unused)),
                                   uint16_t op, const uint8_t *args, uint32_t alen) {
    if (op == 0 && alen >= 4) {
        /* create_surface(new_id) */
        uint32_t off = 0;
        uint32_t new_id = rx_u32(args, &off);
        wl_surface_t *surf = (wl_surface_t *)kmalloc(sizeof(wl_surface_t));
        if (!surf) return;
        /* zero-init */
        uint8_t *p = (uint8_t *)surf;
        for (int i = 0; i < (int)sizeof(wl_surface_t); i++) p[i] = 0;
        surf->id = new_id;
        surf->w  = (int32_t)fb_get_width();
        surf->h  = (int32_t)fb_get_height();
        obj_alloc(c, new_id, OBJ_SURFACE, surf);
    } else if (op == 1 && alen >= 4) {
        /* create_region(new_id) — stub, create opaque placeholder */
        uint32_t off = 0;
        uint32_t new_id = rx_u32(args, &off);
        obj_alloc(c, new_id, OBJ_REGION, (void*)0);
    }
}

static void handle_wl_surface(wl_client_t *c, uint32_t id,
                               uint16_t op, const uint8_t *args, uint32_t alen) {
    wl_obj_t *o = obj_find(c, id);
    if (!o) return;
    wl_surface_t *surf = (wl_surface_t *)o->data;
    if (!surf) return;

    uint32_t off = 0;
    if (op == 0) {
        /* destroy */
        obj_free(c, id);
    } else if (op == 1 && alen >= 12) {
        /* attach(buffer_id, x, y) */
        uint32_t buf_id = rx_u32(args, &off);
        int32_t  bx = (int32_t)rx_u32(args, &off);
        int32_t  by = (int32_t)rx_u32(args, &off);
        if (buf_id == 0) {
            surf->pending = (void*)0;
        } else {
            wl_obj_t *bo = obj_find(c, buf_id);
            if (bo && bo->type == OBJ_BUFFER)
                surf->pending = (wl_buf_t *)bo->data;
        }
        surf->x = bx;
        surf->y = by;
    } else if (op == 3 && alen >= 4) {
        /* frame(callback_id) */
        uint32_t cb_id = rx_u32(args, &off);
        obj_alloc(c, cb_id, OBJ_CALLBACK, (void*)0);
        surf->frame_cb_id = cb_id;
    } else if (op == 6) {
        /* commit() — apply pending state */
        if (surf->current && surf->current != surf->pending) {
            evt_buffer_release(c, 0);  /* we'll release below */
        }
        if (surf->pending) {
            surf->current = surf->pending;
            surf->pending = (void*)0;
        }
        if (surf->current) {
            composite_surface(surf);
        }
        /* Fire frame callback */
        if (surf->frame_cb_id) {
            evt_callback_done(c, surf->frame_cb_id, ++c->serial);
            surf->frame_cb_id = 0;
        }
        /* Send initial configure if not yet done */
        if (!surf->configured && surf->xdg_surface_id) {
            surf->configured = 1;
            evt_xdg_surface_configure(c, surf->xdg_surface_id);
        }
        /* Auto-focus: give keyboard/pointer focus to the first committed surface */
        if (!c->focused_surface_id && surf->xdg_toplevel_id) {
            c->focused_surface_id = surf->id;
            c->last_mx = mouse_get_x();
            c->last_my = mouse_get_y();
            c->last_buttons = 0;
            if (c->keyboard_id)
                evt_keyboard_enter(c, c->keyboard_id, surf->id);
            if (c->pointer_id)
                evt_pointer_enter(c, c->pointer_id, surf->id,
                                  c->last_mx, c->last_my);
        }
    }
    (void)alen;
}

static void handle_wl_shm(wl_client_t *c, uint32_t id __attribute__((unused)),
                            uint16_t op, const uint8_t *args, uint32_t alen) {
    if (op != 0 || alen < 8) return;
    /* create_pool(new_id, fd[SCM_RIGHTS], size) */
    uint32_t off = 0;
    uint32_t new_id = rx_u32(args, &off);
    /* fd argument is in-band as a placeholder in some Wayland messages,
     * but the actual fd arrives via SCM_RIGHTS in the unix socket.
     * We skip the 4-byte fd placeholder and read size. */
    /* NOTE: in the actual Wayland wire protocol the fd does NOT appear in
     * the message body — it's always out-of-band via SCM_RIGHTS.
     * So here alen >= 8 means: new_id(4) + size(4). */
    uint32_t size = rx_u32(args, &off);

    /* Pop the SCM_RIGHTS fd that accompanied this message */
    uint8_t  *kv  = (void*)0;
    uint64_t  fsz = 0;
    unix_fd_pop(c->peer, &kv, &fsz);
    if (!kv) {
        /* No SCM_RIGHTS fd — client may have used an in-band path instead.
         * Fall back to allocating anonymous kernel memory. */
        kv = (uint8_t *)kmalloc(size ? size : 4096);
        fsz = size ? size : 4096;
    }

    wl_pool_t *pool = (wl_pool_t *)kmalloc(sizeof(wl_pool_t));
    if (!pool) return;
    pool->data = kv;
    pool->size = (uint32_t)fsz;
    obj_alloc(c, new_id, OBJ_SHM_POOL, pool);
}

static void handle_wl_shm_pool(wl_client_t *c, uint32_t id,
                                 uint16_t op, const uint8_t *args, uint32_t alen) {
    wl_obj_t *o = obj_find(c, id);
    if (!o || o->type != OBJ_SHM_POOL) return;
    wl_pool_t *pool = (wl_pool_t *)o->data;

    if (op == 0 && alen >= 24) {
        /* create_buffer(new_id, offset, width, height, stride, format) */
        uint32_t off = 0;
        uint32_t new_id  = rx_u32(args, &off);
        int32_t  offset  = (int32_t)rx_u32(args, &off);
        int32_t  width   = (int32_t)rx_u32(args, &off);
        int32_t  height  = (int32_t)rx_u32(args, &off);
        int32_t  stride  = (int32_t)rx_u32(args, &off);
        uint32_t format  = rx_u32(args, &off);

        wl_buf_t *buf = (wl_buf_t *)kmalloc(sizeof(wl_buf_t));
        if (!buf) return;
        buf->data   = pool ? pool->data + offset : (void*)0;
        buf->width  = width;
        buf->height = height;
        buf->stride = stride;
        buf->format = format;
        buf->busy   = 0;
        obj_alloc(c, new_id, OBJ_BUFFER, buf);
    } else if (op == 1) {
        /* destroy */
        obj_free(c, id);
    } else if (op == 2 && alen >= 4) {
        /* resize(size) — update pool size (backing memory stays) */
        uint32_t off = 0;
        if (pool) pool->size = rx_u32(args, &off);
    }
}

static void handle_wl_buffer(wl_client_t *c, uint32_t id,
                               uint16_t op, const uint8_t *args __attribute__((unused)),
                               uint32_t alen __attribute__((unused))) {
    if (op == 0) {
        /* destroy */
        obj_free(c, id);
    }
}

static void handle_xdg_wm_base(wl_client_t *c, uint32_t id,
                                 uint16_t op, const uint8_t *args, uint32_t alen) {
    uint32_t off = 0;
    if (op == 2 && alen >= 8) {
        /* get_xdg_surface(new_id, surface_id) */
        uint32_t new_id  = rx_u32(args, &off);
        uint32_t surf_id = rx_u32(args, &off);
        obj_alloc(c, new_id, OBJ_XDG_SURFACE, (void*)0);
        /* Link xdg_surface → wl_surface */
        wl_obj_t *so = obj_find(c, surf_id);
        if (so && so->type == OBJ_SURFACE && so->data) {
            wl_surface_t *surf = (wl_surface_t *)so->data;
            surf->xdg_surface_id = new_id;
        }
    } else if (op == 3 && alen >= 4) {
        /* pong(serial) — ack our ping */
        (void)rx_u32(args, &off);
    }
    (void)id;
}

static void handle_xdg_surface(wl_client_t *c, uint32_t id,
                                 uint16_t op, const uint8_t *args, uint32_t alen) {
    uint32_t off = 0;
    if (op == 1 && alen >= 4) {
        /* get_toplevel(new_id) */
        uint32_t new_id = rx_u32(args, &off);
        obj_alloc(c, new_id, OBJ_XDG_TOPLEVEL, (void*)0);

        /* Find the wl_surface linked to this xdg_surface and link toplevel */
        for (int i = 0; i < WL_MAX_OBJECTS; i++) {
            if (c->objs[i].type == OBJ_SURFACE && c->objs[i].data) {
                wl_surface_t *s = (wl_surface_t *)c->objs[i].data;
                if (s->xdg_surface_id == id) {
                    s->xdg_toplevel_id = new_id;
                    break;
                }
            }
        }

        /* Send configure to kick off rendering */
        int sw = (int)fb_get_width();
        int sh = (int)fb_get_height();
        evt_xdg_toplevel_configure(c, new_id, sw, sh);
        evt_xdg_surface_configure(c, id);
    } else if (op == 4 && alen >= 4) {
        /* ack_configure(serial) */
        (void)rx_u32(args, &off);
    }
}

static void handle_xdg_toplevel(wl_client_t *c, uint32_t id,
                                  uint16_t op, const uint8_t *args, uint32_t alen) {
    uint32_t off = 0;
    (void)c;
    if (op == 2 && alen >= 4) {
        /* set_title(title) */
        char title[64];
        rx_str(args, &off, title, 64);
        /* Find linked surface and update title */
        for (int i = 0; i < WL_MAX_OBJECTS; i++) {
            if (c->objs[i].type == OBJ_SURFACE && c->objs[i].data) {
                wl_surface_t *s = (wl_surface_t *)c->objs[i].data;
                if (s->xdg_toplevel_id == id) {
                    int j = 0;
                    while (title[j] && j < 63) { s->title[j] = title[j]; j++; }
                    s->title[j] = '\0';
                    break;
                }
            }
        }
    }
    (void)id; (void)alen;
}

static void handle_wl_seat(wl_client_t *c, uint32_t id __attribute__((unused)),
                            uint16_t op, const uint8_t *args, uint32_t alen) {
    if (op == 0 && alen >= 4) {
        /* get_pointer(new_id) */
        uint32_t off = 0;
        uint32_t new_id = rx_u32(args, &off);
        obj_alloc(c, new_id, OBJ_POINTER, (void*)0);
        c->pointer_id = new_id;
        /* Send enter event for focused surface if any */
        if (c->focused_surface_id) {
            evt_pointer_enter(c, new_id, c->focused_surface_id,
                              c->last_mx, c->last_my);
        }
    } else if (op == 1 && alen >= 4) {
        /* get_keyboard(new_id) */
        uint32_t off = 0;
        uint32_t new_id = rx_u32(args, &off);
        obj_alloc(c, new_id, OBJ_KEYBOARD, (void*)0);
        c->keyboard_id = new_id;
        /* Send keymap then enter */
        evt_keyboard_keymap(c, new_id);
        if (c->focused_surface_id)
            evt_keyboard_enter(c, new_id, c->focused_surface_id);
    } else if (op == 2) {
        /* release — wl_seat v5 */
    }
}

static void handle_wl_keyboard(wl_client_t *c __attribute__((unused)),
                                 uint32_t id __attribute__((unused)),
                                 uint16_t op __attribute__((unused)),
                                 const uint8_t *args __attribute__((unused)),
                                 uint32_t alen __attribute__((unused))) {
    /* op=0: release — nothing to do */
}

static void handle_wl_pointer(wl_client_t *c __attribute__((unused)),
                                uint32_t id __attribute__((unused)),
                                uint16_t op __attribute__((unused)),
                                const uint8_t *args __attribute__((unused)),
                                uint32_t alen __attribute__((unused))) {
    /* op=0: set_cursor — ignore  op=1: release */
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Message dispatch                                                         */
/* ─────────────────────────────────────────────────────────────────────── */

static void dispatch(wl_client_t *c, uint32_t obj_id, uint16_t op,
                     const uint8_t *args, uint32_t alen) {
    if (obj_id == 1) {
        handle_wl_display(c, obj_id, op, args, alen);
        return;
    }
    wl_obj_t *o = obj_find(c, obj_id);
    if (!o) return;
    switch (o->type) {
    case OBJ_REGISTRY:    handle_wl_registry(c, obj_id, op, args, alen);    break;
    case OBJ_COMPOSITOR:  handle_wl_compositor(c, obj_id, op, args, alen);  break;
    case OBJ_SURFACE:     handle_wl_surface(c, obj_id, op, args, alen);     break;
    case OBJ_SHM:         handle_wl_shm(c, obj_id, op, args, alen);         break;
    case OBJ_SHM_POOL:    handle_wl_shm_pool(c, obj_id, op, args, alen);    break;
    case OBJ_BUFFER:      handle_wl_buffer(c, obj_id, op, args, alen);      break;
    case OBJ_XDG_WM_BASE: handle_xdg_wm_base(c, obj_id, op, args, alen);   break;
    case OBJ_XDG_SURFACE: handle_xdg_surface(c, obj_id, op, args, alen);   break;
    case OBJ_XDG_TOPLEVEL:handle_xdg_toplevel(c, obj_id, op, args, alen);  break;
    case OBJ_SEAT:        handle_wl_seat(c, obj_id, op, args, alen);        break;
    case OBJ_KEYBOARD:    handle_wl_keyboard(c, obj_id, op, args, alen);    break;
    case OBJ_POINTER:     handle_wl_pointer(c, obj_id, op, args, alen);     break;
    default: break;
    }
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Per-client tick: read + parse messages, flush events                    */
/* ─────────────────────────────────────────────────────────────────────── */

static void client_tick(wl_client_t *c) {
    /* Append incoming bytes to RX buffer */
    uint32_t space = WL_RX_BUF - c->rx_len;
    if (space > 0) {
        int n = unix_rx_pop(c->peer, c->rx + c->rx_len, space);
        if (n > 0) c->rx_len += (uint32_t)n;
    }

    /* Parse complete messages (header = 8 bytes) */
    uint32_t off = 0;
    while (c->rx_len - off >= 8) {
        uint32_t obj_id = (uint32_t)c->rx[off+0]
                        | ((uint32_t)c->rx[off+1]<<8)
                        | ((uint32_t)c->rx[off+2]<<16)
                        | ((uint32_t)c->rx[off+3]<<24);
        uint32_t word2  = (uint32_t)c->rx[off+4]
                        | ((uint32_t)c->rx[off+5]<<8)
                        | ((uint32_t)c->rx[off+6]<<16)
                        | ((uint32_t)c->rx[off+7]<<24);
        uint16_t op   = (uint16_t)(word2 & 0xFFFF);
        uint16_t size = (uint16_t)(word2 >> 16);

        if (size < 8) { off += 8; continue; }  /* malformed */
        if (c->rx_len - off < size) break;      /* incomplete */

        const uint8_t *args = c->rx + off + 8;
        uint32_t alen = size - 8;
        dispatch(c, obj_id, op, args, alen);
        off += size;
    }

    /* Compact RX buffer */
    if (off > 0) {
        uint32_t remaining = c->rx_len - off;
        for (uint32_t i = 0; i < remaining; i++) c->rx[i] = c->rx[off + i];
        c->rx_len = remaining;
    }

    tx_flush(c);
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Accept new clients                                                       */
/* ─────────────────────────────────────────────────────────────────────── */

static void accept_clients(void) {
    if (!g_listen) return;
    while (g_listen->aq_head != g_listen->aq_tail) {
        unix_sock_t *client_sock = g_listen->accept_q[g_listen->aq_head];
        g_listen->aq_head = (g_listen->aq_head + 1) % UNIX_ACCEPT_Q;

        /* Find a free client slot */
        int slot = -1;
        for (int i = 0; i < WL_MAX_CLIENTS; i++) {
            if (!g_clients[i].active) { slot = i; break; }
        }
        if (slot < 0) continue;  /* no room */

        /* Create server-side peer socket */
        unix_sock_t *peer = unix_sock_alloc();
        if (!peer) continue;
        peer->state        = SOCK_ST_CONNECTED;
        peer->peer         = client_sock;
        client_sock->peer  = peer;
        client_sock->state = SOCK_ST_CONNECTED;

        /* Initialise client record */
        wl_client_t *wc = &g_clients[slot];
        uint8_t *p = (uint8_t *)wc;
        for (int i = 0; i < (int)sizeof(wl_client_t); i++) p[i] = 0;
        wc->active = 1;
        wc->peer   = peer;

        /* Pre-create the wl_display object (always id=1) */
        obj_alloc(wc, 1, OBJ_DISPLAY, (void*)0);

        serial_puts("[wayland] client connected\n");
    }
}

/* ─────────────────────────────────────────────────────────────────────── */
/*  Public API                                                               */
/* ─────────────────────────────────────────────────────────────────────── */

void wayland_init(void) {
    /* Create listening socket at /tmp/wayland-0 */
    g_listen = unix_sock_alloc();
    if (!g_listen) {
        serial_puts("[wayland] ERROR: no socket available\n");
        return;
    }
    /* Copy path */
    const char *path = "/tmp/wayland-0";
    int i = 0;
    while (path[i] && i < UNIX_PATH_MAX - 1) { g_listen->path[i] = path[i]; i++; }
    g_listen->path[i] = '\0';
    g_listen->state = SOCK_ST_LISTENING;
    serial_puts("[wayland] listening on /tmp/wayland-0\n");
}

/* Poll keyboard and mouse state, send Wayland input events to focused clients */
static void input_tick(void) {
    /* Keyboard: drain kbd_poll() ring */
    int ch;
    while ((ch = kbd_poll()) != -1) {
        /* ch is the translated ASCII/special char from the kernel kbd driver.
         * For Wayland we need the raw Linux evdev keycode.
         * PS/2 scancode set 1 == Linux evdev keycode for basic range.
         * We store the last pressed scancode via kbd_key_held() — but that only
         * gives state, not events. Instead we use the char to approximate the
         * key: this won't be perfect (no release events from kbd_poll) but gets
         * Brave to receive key presses. */
        uint32_t keycode = 0;
        /* Map common chars to Linux keycodes (Set 1 / evdev) */
        if (ch >= 'a' && ch <= 'z') { keycode = (uint32_t)(ch - 'a' + 30); /* KEY_A=30 */ }
        else if (ch >= 'A' && ch <= 'Z') { keycode = (uint32_t)(ch - 'A' + 30); }
        else if (ch >= '1' && ch <= '9') { keycode = (uint32_t)(ch - '1' + 2); /* KEY_1=2 */ }
        else if (ch == '0') { keycode = 11; }
        else if (ch == ' ') { keycode = 57; } /* KEY_SPACE */
        else if (ch == '\n' || ch == '\r') { keycode = 28; } /* KEY_ENTER */
        else if (ch == '\b' || ch == 127)  { keycode = 14; } /* KEY_BACKSPACE */
        else if (ch == '\t')               { keycode = 15; } /* KEY_TAB */
        else if (ch == 27)                 { keycode = 1;  } /* KEY_ESC */
        /* Function keys from kbd.h special codes */
        else if (ch == (int)KBD_KEY_F1)  { keycode = 59; }
        else if (ch == (int)KBD_KEY_F2)  { keycode = 60; }
        else if (ch == (int)KBD_KEY_F3)  { keycode = 61; }
        else if (ch == (int)KBD_KEY_F4)  { keycode = 62; }
        else if (ch == (int)KBD_KEY_F5)  { keycode = 63; }
        else if (ch == (int)KBD_KEY_F6)  { keycode = 64; }
        else if (ch == (int)KBD_KEY_F7)  { keycode = 65; }
        else if (ch == (int)KBD_KEY_F8)  { keycode = 66; }
        else if (ch == (int)KBD_KEY_F9)  { keycode = 67; }
        else if (ch == (int)KBD_KEY_F10) { keycode = 68; }
        else if (ch == (int)KBD_KEY_F11) { keycode = 87; }
        else if (ch == (int)KBD_KEY_F12) { keycode = 88; }
        if (!keycode) continue;

        for (int i = 0; i < WL_MAX_CLIENTS; i++) {
            wl_client_t *c = &g_clients[i];
            if (!c->active || !c->keyboard_id || !c->focused_surface_id) continue;
            evt_keyboard_key(c, c->keyboard_id, keycode,
                             WL_KEYBOARD_KEY_STATE_PRESSED);
            evt_keyboard_modifiers(c, c->keyboard_id);
            /* Synthesise a release event immediately (kbd_poll has no release) */
            evt_keyboard_key(c, c->keyboard_id, keycode,
                             WL_KEYBOARD_KEY_STATE_RELEASED);
        }
    }

    /* Mouse: check for state changes */
    int32_t mx = mouse_get_x();
    int32_t my = mouse_get_y();
    uint8_t mb = mouse_get_buttons();

    for (int i = 0; i < WL_MAX_CLIENTS; i++) {
        wl_client_t *c = &g_clients[i];
        if (!c->active || !c->pointer_id || !c->focused_surface_id) continue;

        int moved = (mx != c->last_mx || my != c->last_my);
        uint8_t btn_diff = mb ^ c->last_buttons;

        if (moved) {
            evt_pointer_motion(c, c->pointer_id, mx, my);
        }
        /* Check each button bit */
        if (btn_diff & 0x01) {
            evt_pointer_button(c, c->pointer_id, BTN_LEFT,
                               (mb & 0x01) ? WL_POINTER_BUTTON_STATE_PRESSED
                                           : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        if (btn_diff & 0x02) {
            evt_pointer_button(c, c->pointer_id, BTN_RIGHT,
                               (mb & 0x02) ? WL_POINTER_BUTTON_STATE_PRESSED
                                           : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        if (btn_diff & 0x04) {
            evt_pointer_button(c, c->pointer_id, BTN_MIDDLE,
                               (mb & 0x04) ? WL_POINTER_BUTTON_STATE_PRESSED
                                           : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        if (moved || btn_diff)
            evt_pointer_frame(c, c->pointer_id);

        c->last_mx = mx;
        c->last_my = my;
        c->last_buttons = mb;
    }
}

void wayland_tick(void) {
    accept_clients();
    for (int i = 0; i < WL_MAX_CLIENTS; i++) {
        wl_client_t *c = &g_clients[i];
        if (!c->active) continue;
        /* Check if peer disconnected */
        if (!c->peer || c->peer->state != SOCK_ST_CONNECTED) {
            c->active = 0;
            if (c->peer) unix_sock_free(c->peer);
            c->peer = (void*)0;
            serial_puts("[wayland] client disconnected\n");
            continue;
        }
        client_tick(c);
    }
    input_tick();
}
