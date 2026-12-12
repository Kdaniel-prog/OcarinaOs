/*
 * kernel/linux/unix_socket.h — AF_UNIX (Unix domain socket) support
 *
 * Phase M2b of the modern-OS migration.
 * Provides socket(), bind(), listen(), connect(), accept(), send, recv
 * for SOCK_STREAM AF_UNIX sockets so that a future user-space compositor
 * can communicate with client apps via a well-known socket path.
 */
#pragma once
#include <stdint.h>

#define UNIX_PATH_MAX    108
#define UNIX_BUF_SZ      4096   /* bumped for Wayland protocol messages */
#define UNIX_ACCEPT_Q    8
#define UNIX_SOCK_MAX    64     /* more sockets for Wayland clients */

/* ── File-descriptor passing (SCM_RIGHTS) ───────────────────────────────── */
/* When sendmsg() with SCM_RIGHTS is called, the kernel resolves the fds to
 * kernel-virtual shared-memory pointers and stores them here so that the
 * receiving side (or the kernel Wayland server) can access the backing pages. */
#define UNIX_PENDING_FDS 8

typedef struct {
    uint8_t  *kvirt;   /* kernel-virtual address of the shared memory */
    uint64_t  size;    /* byte size of the mapping */
    int       valid;   /* 1 = slot used */
} unix_pending_fd_t;

typedef enum {
    SOCK_ST_FREE       = 0,
    SOCK_ST_UNBOUND    = 1,
    SOCK_ST_LISTENING  = 2,
    SOCK_ST_CONNECTING = 3,   /* client: waiting for accept */
    SOCK_ST_CONNECTED  = 4,
    SOCK_ST_DISCONNECTED = 5,   /* the peer closed its end */
} sock_state_t;

#define UNIX_PASSED_FILES_MAX 16
struct open_file;

typedef struct unix_sock {
    sock_state_t  state;
    char          path[UNIX_PATH_MAX];  /* bound path (listeners) */

    /* RX ring — data sent TO this endpoint */
    uint8_t       rx_buf[UNIX_BUF_SZ];
    volatile uint32_t rx_head, rx_tail;

    /* Connected peer (both directions use each other's rx_buf) */
    struct unix_sock *peer;

    /* Accept queue — only used by listening sockets */
    struct unix_sock *accept_q[UNIX_ACCEPT_Q];
    volatile int  aq_head, aq_tail;

    /* Pending fd transfers (SCM_RIGHTS) — received fds enqueued here */
    unix_pending_fd_t pending_fds[UNIX_PENDING_FDS];
    int               pd_head, pd_tail;

    /* Open files received with SCM_RIGHTS, handed to the next recvmsg */
    struct open_file *passed_files[UNIX_PASSED_FILES_MAX];
    int               passed_head, passed_count;
    int               has_file;         /* wrapped in an open file (0 = kernel-side endpoint) */
    int               write_shutdown;   /* shutdown(SHUT_WR): the peer reads end-of-file */
} unix_sock_t;

/* Allocate / free sockets from static pool */
unix_sock_t *unix_sock_alloc(void);
void         unix_sock_free(unix_sock_t *s);

/* Find a listening socket by path (NULL if not found) */
unix_sock_t *unix_sock_find(const char *path);

/* Push / pop a pending fd transfer.  Returns 1 on success, 0 on queue full/empty. */
static inline int unix_fd_push(unix_sock_t *s, uint8_t *kvirt, uint64_t size) {
    int next = (s->pd_tail + 1) % UNIX_PENDING_FDS;
    if (next == s->pd_head) return 0;   /* full */
    s->pending_fds[s->pd_tail].kvirt  = kvirt;
    s->pending_fds[s->pd_tail].size   = size;
    s->pending_fds[s->pd_tail].valid  = 1;
    s->pd_tail = next;
    return 1;
}

static inline int unix_fd_pop(unix_sock_t *s, uint8_t **kvirt_out, uint64_t *size_out) {
    if (s->pd_head == s->pd_tail) return 0;   /* empty */
    unix_pending_fd_t *e = &s->pending_fds[s->pd_head];
    if (!e->valid) { s->pd_head = (s->pd_head + 1) % UNIX_PENDING_FDS; return 0; }
    *kvirt_out = e->kvirt;
    *size_out  = e->size;
    e->valid   = 0;
    s->pd_head = (s->pd_head + 1) % UNIX_PENDING_FDS;
    return 1;
}

/* Ring buffer helpers (inlined for speed) */
static inline int unix_rx_push(unix_sock_t *s, const uint8_t *data, uint32_t len) {
    uint32_t written = 0;
    while (written < len) {
        uint32_t next = (s->rx_tail + 1) % UNIX_BUF_SZ;
        if (next == s->rx_head) break;   /* full */
        s->rx_buf[s->rx_tail] = data[written++];
        s->rx_tail = next;
    }
    return (int)written;
}

static inline int unix_rx_pop(unix_sock_t *s, uint8_t *buf, uint32_t len) {
    uint32_t read = 0;
    while (read < len && s->rx_head != s->rx_tail) {
        buf[read++] = s->rx_buf[s->rx_head];
        s->rx_head  = (s->rx_head + 1) % UNIX_BUF_SZ;
    }
    return (int)read;
}
