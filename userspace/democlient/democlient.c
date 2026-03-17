/*
 * userspace/democlient/democlient.c — Demo window client for OcarinaOs compositor
 *
 * Flow:
 *   1. Connect to /run/ocarina/compositor.sock (retry until compositor is up)
 *   2. Send MSG_CREATE_WINDOW (400×300 at position 120,80, title "Demo")
 *   3. Receive MSG_WINDOW_CREATED → get shm_name + shm_size
 *   4. Open /dev/shm/<name>, mmap MAP_SHARED → pixel buffer
 *   5. Render loop (~30 fps):
 *      - Draw animated RGB gradient (proves pixels reach framebuffer)
 *      - Send MSG_COMMIT_BUFFER
 *      - Poll for MSG_INPUT_EVENT; log key presses to serial
 */

#include "../compositor/proto.h"
#include "../libc/syscall.h"

#define COMP_SOCK  "/run/ocarina/compositor.sock"
#define WIN_X      120
#define WIN_Y      80
#define WIN_W      400
#define WIN_H      300
#define WIN_TITLE  "Demo"

/* ── Connect to compositor (retry until it is listening) ─────────────────── */

static int connect_to_compositor(void) {
    sockaddr_un_t addr;
    mem_set(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    str_copy(addr.sun_path, COMP_SOCK);

    for (;;) {
        int sock = (int)sys_socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { serial_log("[demo] socket() failed\n"); sys_exit(1); }

        int64_t r = sys_connect(sock, &addr, sizeof(addr));
        if (r == 0) {
            serial_log("[demo] connected to compositor\n");
            return sock;
        }

        /* Compositor not ready yet — close and yield before retrying */
        sys_close(sock);
        sys_yield();
    }
}

/* ── Blocking recv (poll then read) ─────────────────────────────────────── */

static int64_t recv_blocking(int fd, void *buf, uint64_t len) {
    pollfd_t pfd;
    pfd.fd     = fd;
    pfd.events = POLLIN;

    for (;;) {
        pfd.revents = 0;
        sys_poll(&pfd, 1, 50);
        if (pfd.revents & POLLIN) break;
        if (pfd.revents & POLLHUP) return -1;
    }
    return sys_recv(fd, buf, len);
}

/* ── Render one frame into the pixel buffer ──────────────────────────────── */

static void render_frame(uint32_t *pixels, int32_t w, int32_t h, uint32_t frame) {
    uint8_t b_base = (uint8_t)(frame & 0xFF);

    for (int32_t y = 0; y < h; y++) {
        uint8_t g_ch = (uint8_t)((y * 255) / h);
        for (int32_t x = 0; x < w; x++) {
            uint8_t r = (uint8_t)((x * 255) / w);
            uint8_t b = (uint8_t)((b_base + (uint8_t)(x ^ y)) & 0xFF);
            pixels[y * w + x] = 0xFF000000u
                               | ((uint32_t)r << 16)
                               | ((uint32_t)g_ch << 8)
                               | (uint32_t)b;
        }
    }
}

/* ── Main ────────────────────────────────────────────────────────────────── */

void client_main(void) {
    serial_log("[demo] starting\n");

    /* ── 1. Connect ── */
    int sock = connect_to_compositor();

    /* ── 2. Send MSG_CREATE_WINDOW ── */
    msg_create_window_t req;
    mem_set(&req, 0, sizeof(req));
    req.hdr.type = MSG_CREATE_WINDOW;
    req.hdr.size = sizeof(req);
    req.x = WIN_X;
    req.y = WIN_Y;
    req.w = WIN_W;
    req.h = WIN_H;
    str_copy(req.title, WIN_TITLE);
    sys_send(sock, &req, sizeof(req));
    serial_log("[demo] MSG_CREATE_WINDOW sent\n");

    /* ── 3. Receive MSG_WINDOW_CREATED ── */
    msg_window_created_t reply;
    mem_set(&reply, 0, sizeof(reply));
    int64_t n = recv_blocking(sock, &reply, sizeof(reply));
    if (n <= 0 || reply.hdr.type != MSG_WINDOW_CREATED) {
        serial_log("[demo] no reply from compositor\n");
        sys_exit(1);
    }
    serial_log("[demo] window created, shm=");
    serial_log(reply.shm_name);
    serial_log("\n");

    /* ── 4. Open and map shared memory ── */
    char shm_path[80];
    str_copy(shm_path, "/dev/shm/");
    str_copy(shm_path + 9, reply.shm_name);

    int shm_fd = (int)sys_open(shm_path, 2 /*O_RDWR*/);
    if (shm_fd < 0) {
        serial_log("[demo] cannot open shm\n");
        sys_exit(1);
    }

    uint32_t *pixels = (uint32_t *)sys_mmap(
        (void *)0, reply.shm_size,
        PROT_READ | PROT_WRITE, MAP_SHARED,
        shm_fd, 0
    );
    if ((int64_t)pixels < 0) {
        serial_log("[demo] mmap shm failed\n");
        sys_exit(1);
    }
    serial_log("[demo] pixel buffer mapped\n");

    /* ── 5. Render loop ── */
    msg_commit_t commit;
    mem_set(&commit, 0, sizeof(commit));
    commit.hdr.type  = MSG_COMMIT_BUFFER;
    commit.hdr.size  = sizeof(commit);
    commit.window_id = reply.window_id;

    pollfd_t pfd;
    pfd.fd     = sock;
    pfd.events = POLLIN;

    uint32_t frame = 0;
    for (;;) {
        /* Draw pixels */
        render_frame(pixels, reply.w, reply.h, frame++);

        /* Tell compositor pixels are ready */
        commit.damage_x = 0; commit.damage_y = 0;
        commit.damage_w = (uint32_t)reply.w;
        commit.damage_h = (uint32_t)reply.h;
        sys_send(sock, &commit, sizeof(commit));

        /* Poll for input events (~33 ms = ~30 fps) */
        pfd.revents = 0;
        int64_t ready = sys_poll(&pfd, 1, 33);

        if (ready > 0 && (pfd.revents & POLLIN)) {
            msg_input_t ev;
            int64_t r = sys_recv(sock, &ev, sizeof(ev));
            if (r > 0 && ev.hdr.type == MSG_INPUT_EVENT) {
                if (ev.ev_type == EV_KEY && ev.ev_value == 1) {
                    /* Key press — log scancode to serial */
                    char buf[32];
                    char *p = buf;
                    str_copy(p, "[demo] key=0x");
                    p += 13;
                    /* Hex encode ev_code */
                    static const char hex[] = "0123456789ABCDEF";
                    *p++ = hex[(ev.ev_code >> 8) & 0xF];
                    *p++ = hex[(ev.ev_code >> 4) & 0xF];
                    *p++ = hex[(ev.ev_code >> 0) & 0xF];
                    *p++ = '\n'; *p = '\0';
                    serial_log(buf);
                }
            }
        }
    }
}
