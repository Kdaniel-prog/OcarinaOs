/*
 * distribution/userspace/compositor/proto.h — IPC protocol between compositor and clients
 *
 * Transport: AF_UNIX SOCK_STREAM on /run/ocarina/compositor.sock
 * Pixel buffers: NOT sent over socket — use sys_shm_create + mmap MAP_SHARED.
 *
 * Message flow:
 *   Client connects → sends MSG_CREATE_WINDOW
 *   Compositor → replies MSG_WINDOW_CREATED (contains shm_name)
 *   Client → maps /dev/shm/<shm_name>, draws pixels
 *   Client → sends MSG_COMMIT_BUFFER (compositor re-composites)
 *   Compositor → sends MSG_INPUT_EVENT to focused client
 *   Client → sends MSG_DESTROY_WINDOW before close()
 */
#pragma once
#include <stdint.h>

/* ── Message type codes ──────────────────────────────────────────────────── */

#define MSG_CREATE_WINDOW   1   /* client → compositor */
#define MSG_WINDOW_CREATED  2   /* compositor → client  */
#define MSG_DESTROY_WINDOW  3   /* client → compositor */
#define MSG_COMMIT_BUFFER   4   /* client → compositor: pixels ready in shm */
#define MSG_INPUT_EVENT     5   /* compositor → client: forwarded evdev event */

/* ── Base header (all messages start with this) ──────────────────────────── */

typedef struct {
    uint32_t type;   /* MSG_* */
    uint32_t size;   /* total message size in bytes (including header) */
} msg_hdr_t;

/* ── MSG_CREATE_WINDOW ───────────────────────────────────────────────────── */

typedef struct {
    msg_hdr_t hdr;
    int32_t   x, y;        /* requested position */
    int32_t   w, h;        /* requested size */
    char      title[32];
} msg_create_window_t;

/* ── MSG_WINDOW_CREATED ──────────────────────────────────────────────────── */

typedef struct {
    msg_hdr_t hdr;
    uint32_t  window_id;        /* assigned by compositor */
    int32_t   x, y, w, h;      /* actual position/size granted */
    char      shm_name[64];     /* open /dev/shm/<shm_name> and mmap MAP_SHARED */
    uint32_t  shm_size;         /* size in bytes (w * h * 4, XRGB8888) */
} msg_window_created_t;

/* ── MSG_DESTROY_WINDOW ──────────────────────────────────────────────────── */

typedef struct {
    msg_hdr_t hdr;
    uint32_t  window_id;
} msg_destroy_window_t;

/* ── MSG_COMMIT_BUFFER ───────────────────────────────────────────────────── */

typedef struct {
    msg_hdr_t hdr;
    uint32_t  window_id;
    uint32_t  damage_x, damage_y, damage_w, damage_h;  /* dirty region (0=all) */
} msg_commit_t;

/* ── MSG_INPUT_EVENT ─────────────────────────────────────────────────────── */

typedef struct {
    msg_hdr_t hdr;
    uint32_t  window_id;   /* target window (currently focused) */
    uint16_t  ev_type;     /* EV_KEY=1, EV_REL=2, EV_SYN=0 */
    uint16_t  ev_code;
    int32_t   ev_value;
} msg_input_t;

/* ── evdev constants (used in MSG_INPUT_EVENT) ───────────────────────────── */

#define EV_SYN     0
#define EV_KEY     1
#define EV_REL     2
#define REL_X      0
#define REL_Y      1
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
