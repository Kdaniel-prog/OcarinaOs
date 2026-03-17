/*
 * userspace/compositor/compositor.c — OcarinaOs user-space compositor
 *
 * Architecture:
 *   /dev/fb0       → mmap MAP_SHARED → direct framebuffer writes
 *   /dev/input/event0,event1 → evdev keyboard/mouse events
 *   /run/ocarina/compositor.sock → AF_UNIX server for client windows
 *   /dev/shm/<name> → shared pixel buffers (one per window)
 *
 * Loop: poll(16ms) → handle input → handle clients → composite → sleep
 */

#include "proto.h"
#include "../libc/syscall.h"

/* ── Config ──────────────────────────────────────────────────────────────── */

#define MAX_WINDOWS     4
#define SOCK_PATH       "/run/ocarina/compositor.sock"
#define TITLE_H         24      /* pixels: title bar height */
#define TITLE_COLOR     0xFF2D2D2D
#define BORDER_COLOR    0xFF555555
#define DESKTOP_COLOR   0xFF1A1A2E
#define TEXT_COLOR      0xFFEEEEEE

/* ── Framebuffer info (read from /dev/fb0 at offset 0) ───────────────────── */

typedef struct { uint32_t width, height, pitch, bpp; } fb_info_t;

/* ── evdev input event (matches kernel devfs layout) ─────────────────────── */

typedef struct {
    uint64_t time_sec, time_usec;
    uint16_t type, code;
    int32_t  value;
} input_event_t;

/* ── Window record ───────────────────────────────────────────────────────── */

typedef struct {
    int      used;
    uint32_t id;
    int      client_fd;
    int32_t  x, y, w, h;
    char     title[32];
    char     shm_name[64];
    uint32_t shm_size;
    uint32_t *pixels;      /* mapped from /dev/shm/<shm_name> */
    int      shm_fd;
} window_t;

/* ── State ───────────────────────────────────────────────────────────────── */

static uint32_t *g_fb        = (void *)0;
static uint32_t  g_fb_w      = 0;
static uint32_t  g_fb_h      = 0;
static uint32_t  g_fb_pitch  = 0;   /* bytes per row */

static window_t  g_wins[MAX_WINDOWS];
static int       g_focused      = -1;   /* index into g_wins */
static uint32_t  g_next_id      = 1;
static int       g_server_fd    = -1;
static int       g_desktop_drawn = 0;   /* cleared to desktop colour once */

/* ── Drawing helpers ─────────────────────────────────────────────────────── */

static void fb_fill_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) {
    for (int32_t row = y; row < y + h; row++) {
        if (row < 0 || (uint32_t)row >= g_fb_h) continue;
        uint32_t *line = (uint32_t *)((uint8_t *)g_fb + row * g_fb_pitch);
        for (int32_t col = x; col < x + w; col++) {
            if (col < 0 || (uint32_t)col >= g_fb_w) continue;
            line[col] = color;
        }
    }
}

/* Blit window pixels from shm buffer to framebuffer (clip to screen). */
static void blit_window(window_t *win) {
    if (!win->pixels) return;
    for (int32_t row = 0; row < win->h; row++) {
        int32_t fb_y = win->y + TITLE_H + row;
        if (fb_y < 0 || (uint32_t)fb_y >= g_fb_h) continue;
        uint32_t *fb_line = (uint32_t *)((uint8_t *)g_fb + fb_y * g_fb_pitch);
        uint32_t *src     = win->pixels + row * (uint32_t)win->w;
        for (int32_t col = 0; col < win->w; col++) {
            int32_t fb_x = win->x + col;
            if (fb_x < 0 || (uint32_t)fb_x >= g_fb_w) continue;
            fb_line[fb_x] = src[col];
        }
    }
}

/* Draw a 5×7 pixel glyph for printable ASCII using a tiny 1-bit font.
 * Used to label title bars without PSF dependency in user-space. */
static const uint8_t g_font5x7[95][7] = {
    /* 0x20 space */ { 0x00,0x00,0x00,0x00,0x00,0x00,0x00 },
    /* 0x21 !     */ { 0x04,0x04,0x04,0x04,0x00,0x04,0x00 },
    /* ... minimal set — only letters/digits needed for titles */
    /* We skip detailed bitmaps; title bar just shows a filled rect for now */
};

static void draw_title_bar(window_t *win) {
    uint32_t color = (win == &g_wins[g_focused]) ? 0xFF3D3D8A : TITLE_COLOR;
    fb_fill_rect(win->x, win->y, win->w, TITLE_H, color);
    /* thin border below title */
    fb_fill_rect(win->x, win->y + TITLE_H - 1, win->w, 1, BORDER_COLOR);
    /* close button (8×8 red square at top-right) */
    fb_fill_rect(win->x + win->w - 12, win->y + 4, 8, 8, 0xFFCC3333);
}

/* ── Compositor pass ─────────────────────────────────────────────────────── */

static void composite(void) {
    /* Fill desktop background ONCE on the first composite.
     * After that, windows supply their own backgrounds — clearing the full
     * screen every frame causes the dark-blue flash the user sees as flicker. */
    if (!g_desktop_drawn) {
        fb_fill_rect(0, 0, (int32_t)g_fb_w, (int32_t)g_fb_h, DESKTOP_COLOR);
        g_desktop_drawn = 1;
    }

    /* Draw each window bottom-to-top (index 0 = bottom) */
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (!g_wins[i].used) continue;
        draw_title_bar(&g_wins[i]);
        blit_window(&g_wins[i]);
    }
}

/* ── Window management ───────────────────────────────────────────────────── */

static window_t *win_find_by_id(uint32_t id) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_wins[i].used && g_wins[i].id == id) return &g_wins[i];
    return (void *)0;
}

static window_t *win_find_by_fd(int fd) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_wins[i].used && g_wins[i].client_fd == fd) return &g_wins[i];
    return (void *)0;
}

static window_t *win_alloc(void) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!g_wins[i].used) return &g_wins[i];
    return (void *)0;
}

static void win_free(window_t *win) {
    if (!win) return;
    if (win->pixels) sys_munmap(win->pixels, win->shm_size);
    if (win->shm_fd >= 0) sys_close(win->shm_fd);
    if (win->client_fd >= 0) sys_close(win->client_fd);
    mem_set(win, 0, sizeof(*win));
    win->client_fd = -1;
    win->shm_fd    = -1;
}

/* ── Handle MSG_CREATE_WINDOW from a client ─────────────────────────────── */

static void handle_create_window(int client_fd, msg_create_window_t *msg) {
    window_t *win = win_alloc();
    if (!win) {
        serial_log("[comp] no window slots\n");
        return;
    }

    /* Clamp position/size to screen */
    int32_t w = msg->w > 0 ? msg->w : 400;
    int32_t h = msg->h > 0 ? msg->h : 300;
    if ((uint32_t)w > g_fb_w) w = (int32_t)g_fb_w;
    if ((uint32_t)h > g_fb_h - (uint32_t)TITLE_H) h = (int32_t)(g_fb_h - (uint32_t)TITLE_H);
    int32_t x = msg->x >= 0 ? msg->x : 32;
    int32_t y = msg->y >= 0 ? msg->y : 32;

    /* Build shm name: "win<id>" */
    char shm_name[64] = "win";
    char tmp[12]; char *p = tmp;
    uint32_t id = g_next_id++;
    uint32_t v = id;
    if (!v) { *p++ = '0'; }
    else { char d[12]; int n=0; while(v){d[n++]=(char)('0'+v%10);v/=10;}
           for(int i=n-1;i>=0;i--)*p++=d[i]; }
    *p = '\0';
    /* append tmp to shm_name */
    char *dst = shm_name + 3;
    for (char *s = tmp; *s; ) *dst++ = *s++;
    *dst = '\0';

    uint32_t shm_size = (uint32_t)(w * h * 4);

    /* Create the SHM object */
    int64_t shm_fd = sys_shm_create(shm_name, shm_size);
    if (shm_fd < 0) {
        serial_log("[comp] sys_shm_create failed\n");
        return;
    }

    /* Map the shm for compositor-side compositing */
    void *pixels = sys_mmap((void*)0, shm_size, PROT_READ|PROT_WRITE, MAP_SHARED, (int)shm_fd, 0);
    if ((int64_t)pixels < 0) {
        serial_log("[comp] mmap shm failed\n");
        sys_close((int)shm_fd);
        return;
    }

    win->used      = 1;
    win->id        = id;
    win->client_fd = client_fd;
    win->x = x; win->y = y; win->w = w; win->h = h;
    win->shm_size  = shm_size;
    win->shm_fd    = (int)shm_fd;
    win->pixels    = (uint32_t *)pixels;
    str_copy(win->shm_name, shm_name);

    /* Copy title */
    int ti = 0;
    while (ti < 31 && msg->title[ti]) { win->title[ti] = msg->title[ti]; ti++; }
    win->title[ti] = '\0';

    g_focused = (int)(win - g_wins);

    /* Send MSG_WINDOW_CREATED */
    msg_window_created_t reply;
    mem_set(&reply, 0, sizeof(reply));
    reply.hdr.type  = MSG_WINDOW_CREATED;
    reply.hdr.size  = sizeof(reply);
    reply.window_id = id;
    reply.x = x; reply.y = y; reply.w = w; reply.h = h;
    str_copy(reply.shm_name, shm_name);
    reply.shm_size  = shm_size;
    sys_send(client_fd, &reply, sizeof(reply));

    serial_log("[comp] window created id=");
    serial_log(shm_name);
    serial_log("\n");
}

/* ── Handle messages from a connected client ─────────────────────────────── */

static void handle_client(int client_fd) {
    msg_hdr_t hdr;
    int64_t n = sys_recv(client_fd, &hdr, sizeof(hdr));
    if (n <= 0) {
        /* Client disconnected */
        window_t *win = win_find_by_fd(client_fd);
        if (win) {
            serial_log("[comp] client disconnected, removing window\n");
            if (g_focused == (int)(win - g_wins)) g_focused = -1;
            win_free(win);
        } else if (n < 0) {
            /* Hard error on a pending slot — clean up */
            for (int i = 0; i < MAX_WINDOWS; i++) {
                if (!g_wins[i].used && g_wins[i].client_fd == client_fd) {
                    g_wins[i].client_fd = -1;
                    break;
                }
            }
            sys_close(client_fd);
        }
        /* n==0 on a pending slot means no data yet — leave it open */
        return;
    }
    if ((uint64_t)n < sizeof(hdr)) return;

    if (hdr.type == MSG_CREATE_WINDOW) {
        msg_create_window_t msg;
        mem_set(&msg, 0, sizeof(msg));
        msg.hdr = hdr;
        uint64_t body = hdr.size - sizeof(hdr);
        if (body > sizeof(msg) - sizeof(hdr)) body = sizeof(msg) - sizeof(hdr);
        sys_recv(client_fd, (uint8_t *)&msg + sizeof(hdr), body);
        handle_create_window(client_fd, &msg);

    } else if (hdr.type == MSG_COMMIT_BUFFER) {
        msg_commit_t msg;
        uint64_t body = hdr.size - sizeof(hdr);
        if (body > sizeof(msg) - sizeof(hdr)) body = sizeof(msg) - sizeof(hdr);
        sys_recv(client_fd, (uint8_t *)&msg + sizeof(hdr), body);
        /* pixels are already in the shm — just re-composite next frame */

    } else if (hdr.type == MSG_DESTROY_WINDOW) {
        msg_destroy_window_t msg;
        uint64_t body = hdr.size - sizeof(hdr);
        if (body > sizeof(msg) - sizeof(hdr)) body = sizeof(msg) - sizeof(hdr);
        sys_recv(client_fd, (uint8_t *)&msg + sizeof(hdr), body);
        window_t *win = win_find_by_id(msg.window_id);
        if (win) {
            if (g_focused == (int)(win - g_wins)) g_focused = -1;
            win_free(win);
        }
    }
}

/* ── Forward an input event to the focused window ───────────────────────── */

static void forward_input(uint16_t type, uint16_t code, int32_t value) {
    if (g_focused < 0) return;
    window_t *win = &g_wins[g_focused];
    if (!win->used) return;

    msg_input_t ev;
    ev.hdr.type  = MSG_INPUT_EVENT;
    ev.hdr.size  = sizeof(ev);
    ev.window_id = win->id;
    ev.ev_type   = type;
    ev.ev_code   = code;
    ev.ev_value  = value;
    sys_send(win->client_fd, &ev, sizeof(ev));
}

/* ── Main ────────────────────────────────────────────────────────────────── */

void compositor_main(void) {
    serial_log("[comp] starting\n");

    /* ── Open and map /dev/fb0 ── */
    int fb_fd = (int)sys_open("/dev/fb0", 2 /*O_RDWR*/);
    if (fb_fd < 0) { serial_log("[comp] cannot open /dev/fb0\n"); sys_exit(1); }

    fb_info_t info;
    sys_read(fb_fd, &info, sizeof(info));

    g_fb_w     = info.width;
    g_fb_h     = info.height;
    g_fb_pitch = info.pitch;

    {
        char dbg[64]; char *p = dbg;
        const char *s = "[comp] fb "; while(*s) *p++=*s++;
        uint32_t v = g_fb_w; char d[12]; int n=0;
        if(!v){*p++='0';}else{while(v){d[n++]=(char)('0'+v%10);v/=10;}for(int i=n-1;i>=0;i--)*p++=d[i];}
        *p++='x'; v=g_fb_h; n=0;
        if(!v){*p++='0';}else{while(v){d[n++]=(char)('0'+v%10);v/=10;}for(int i=n-1;i>=0;i--)*p++=d[i];}
        *p++='\n'; *p='\0'; serial_log(dbg);
    }
    if (g_fb_w == 0 || g_fb_h == 0) { serial_log("[comp] ERROR: zero fb dims\n"); sys_exit(1); }

    uint64_t fb_size = (uint64_t)info.height * info.pitch;
    g_fb = (uint32_t *)sys_mmap((void*)0, fb_size, PROT_READ|PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if ((int64_t)g_fb < 0) { serial_log("[comp] mmap fb0 failed\n"); sys_exit(1); }

    serial_log("[comp] fb0 mapped\n");

    /* ── Open input devices ── */
    int kbd_fd   = (int)sys_open("/dev/input/event0", 0 /*O_RDONLY*/);
    int mouse_fd = (int)sys_open("/dev/input/event1", 0);
    if (kbd_fd < 0 || mouse_fd < 0) {
        serial_log("[comp] warning: input device open failed\n");
    }

    /* ── Create AF_UNIX server socket ── */
    g_server_fd = (int)sys_socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_server_fd < 0) { serial_log("[comp] socket() failed\n"); sys_exit(1); }

    sockaddr_un_t addr;
    mem_set(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    str_copy(addr.sun_path, SOCK_PATH);

    if (sys_bind(g_server_fd, &addr, sizeof(addr)) < 0) {
        serial_log("[comp] bind() failed\n"); sys_exit(1);
    }
    if (sys_listen(g_server_fd, 8) < 0) {
        serial_log("[comp] listen() failed\n"); sys_exit(1);
    }

    serial_log("[comp] listening on " SOCK_PATH "\n");

    /* ── Initialise window slots ── */
    for (int i = 0; i < MAX_WINDOWS; i++) {
        mem_set(&g_wins[i], 0, sizeof(g_wins[i]));
        g_wins[i].client_fd = -1;
        g_wins[i].shm_fd    = -1;
    }

    /* ── Do NOT composite yet — let the kernel splash finish first ── */

    /* ── Main loop ── */
    for (;;) {
        /* Build poll set: server + kbd + mouse + all client fds */
        pollfd_t pfds[3 + MAX_WINDOWS];
        int nfds = 0;

        int srv_idx   = nfds;
        pfds[nfds].fd = g_server_fd;
        pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;

        int kbd_idx   = nfds;
        pfds[nfds].fd = kbd_fd;
        pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;

        int mouse_idx = nfds;
        pfds[nfds].fd = mouse_fd;
        pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;

        int win_base  = nfds;
        for (int i = 0; i < MAX_WINDOWS; i++) {
            /* Poll active windows AND pending slots waiting for CREATE_WINDOW */
            pfds[nfds].fd = (g_wins[i].used || g_wins[i].client_fd >= 0)
                            ? g_wins[i].client_fd : -1;
            pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }

        /* 16 ms ≈ 60 fps */
        sys_poll(pfds, (uint64_t)nfds, 16);

        /* ── New client connection ── */
        if (pfds[srv_idx].revents & POLLIN) {
            int64_t cfd = sys_accept(g_server_fd);
            if (cfd >= 0) {
                /* client will send MSG_CREATE_WINDOW next */
                serial_log("[comp] new client\n");
                /* We'll handle it on the next poll iteration when client_fd becomes POLLIN */
                /* For now, create a temporary holding — find a free win slot and set fd */
                for (int i = 0; i < MAX_WINDOWS; i++) {
                    if (!g_wins[i].used && g_wins[i].client_fd < 0) {
                        g_wins[i].client_fd = (int)cfd;
                        break;
                    }
                }
            }
        }

        /* ── Keyboard input ── */
        if ((pfds[kbd_idx].revents & POLLIN) && kbd_fd >= 0) {
            input_event_t ev;
            while (sys_read(kbd_fd, &ev, sizeof(ev)) == (int64_t)sizeof(ev)) {
                forward_input(ev.type, ev.code, ev.value);
            }
        }

        /* ── Mouse input ── */
        if ((pfds[mouse_idx].revents & POLLIN) && mouse_fd >= 0) {
            input_event_t ev;
            while (sys_read(mouse_fd, &ev, sizeof(ev)) == (int64_t)sizeof(ev)) {
                forward_input(ev.type, ev.code, ev.value);
            }
        }

        /* ── Client messages ── */
        int dirty = 0;
        for (int i = 0; i < MAX_WINDOWS; i++) {
            if (pfds[win_base + i].revents & POLLIN) {
                handle_client(g_wins[i].client_fd);
                dirty = 1;
            }
        }

        /* Pending (not-yet-used) slots are now included in pfds via win_base,
         * so no secondary poll needed here. */

        /* Only composite when a client sent new data (dirty) AND a window
         * exists.  Skipping unconditional repaints eliminates the dark-blue
         * flash caused by clearing the FB every 16 ms regardless of updates. */
        if (dirty) {
            int has_window = 0;
            for (int i = 0; i < MAX_WINDOWS; i++)
                if (g_wins[i].used) { has_window = 1; break; }
            if (has_window) composite();
        }
    }
}
