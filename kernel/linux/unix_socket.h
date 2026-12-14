/* AF_UNIX stream sockets: heap-allocated endpoints, path namespace, SCM_RIGHTS queues (see docs/linux-abi.md). */
#pragma once
#include <stdint.h>
#include "wait.h"
#include "linux_uapi.h"

#define UNIX_PATH_MAX    108
#define UNIX_BUF_SZ      4096   /* bumped for Wayland protocol messages */
#define UNIX_ACCEPT_Q    8

/* ── File-descriptor passing (SCM_RIGHTS) ───────────────────────────────── */
/* Kernel-virtual views of passed shared-memory files, for the in-kernel Wayland server. */
#define UNIX_PENDING_FDS 8

typedef struct {
    uint8_t  *kvirt;   /* kernel-virtual address of the shared memory */
    uint64_t  size;    /* byte size of the mapping */
    int       valid;   /* 1 = slot used */
} unix_pending_fd_t;

typedef enum {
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
    uint8_t      *rx_buf;               /* one page, UNIX_BUF_SZ bytes */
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
    struct ucred      peer_credentials; /* SO_PEERCRED: the peer at connect, the owner itself once listening */
    int               has_peer_credentials;
    int               pass_credentials; /* SO_PASSCRED */
    struct ucred      sender_credentials;   /* SCM_CREDENTIALS of the data written last into rx_buf */
    int               write_shutdown;   /* shutdown(SHUT_WR): the peer reads end-of-file */
    linux_wait_queue_t queue;           /* data, room, connections or a state change on this endpoint */
    struct unix_sock *next_socket;      /* list of live sockets searched by unix_sock_find */
    struct unix_sock *previous_socket;
} unix_sock_t;

/* Allocate (zeroed, unbound) / free an endpoint; NULL when memory is exhausted */
unix_sock_t *unix_sock_alloc(void);
void         unix_sock_free(unix_sock_t *socket);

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

/* Wakes the endpoint's waiters; a kernel-side endpoint (no open file) asks the in-kernel Wayland server to look. */
void unix_sock_wake(unix_sock_t *socket, int events);
/* Ring buffer: push wakes the receiver (POLLIN), pop wakes the sender (POLLOUT); both return bytes moved. */
int  unix_rx_push(unix_sock_t *socket, const uint8_t *data, uint32_t length);
int  unix_rx_pop(unix_sock_t *socket, uint8_t *buffer, uint32_t length);
