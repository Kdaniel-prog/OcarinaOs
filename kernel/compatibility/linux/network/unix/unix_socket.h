/* AF_UNIX stream sockets: heap-allocated endpoints, path namespace, SCM_RIGHTS queues (see docs/kernel/linux-abi.md). */
#pragma once
#include <stdint.h>
#include "compatibility/linux/process/wait.h"
#include "compatibility/linux/linux_uapi.h"
#include "lib/locks/sleep_lock.h"

#define UNIX_PATH_MAX    108
#define UNIX_BUF_SZ      4096
#define UNIX_ACCEPT_Q    8

typedef enum {
    SOCK_ST_UNBOUND    = 1,
    SOCK_ST_LISTENING  = 2,
    SOCK_ST_CONNECTING = 3,   /* client: waiting for accept */
    SOCK_ST_CONNECTED  = 4,
    SOCK_ST_DISCONNECTED = 5,   /* the peer closed its end */
    SOCK_ST_CLOSED     = 6,   /* a released listener that a connect still holds by a reference */
} sock_state_t;

#define UNIX_PASSED_FILES_MAX 16
struct open_file;
struct vnode;

typedef struct {
    struct open_file *file;
    uint64_t          message_start;    /* stream position of the first byte of the message that carried it */
    uint64_t          message_end;      /* stream position just past that message */
} unix_passed_file_t;

/* Shared by both ends; its mutex guards the rings, peers, passed files and disconnect (linux-abi.md, "Sockets"). */
typedef struct unix_connection {
    sleep_lock_t mutex;
    int          reference_count;   /* one per end */
} unix_connection_t;

typedef struct unix_sock {
    sock_state_t  state;                /* read without a lock: connection is set before it becomes connected */
    uint32_t      reference_count;      /* the file or accept queue, plus lookups in progress (Linux sock_hold) */
    sleep_lock_t  state_lock;           /* bind, listen, connect and the accept queue (Linux unix_state_lock) */
    unix_connection_t *connection;      /* NULL until connected */
    sleep_lock_t  receive_mutex;        /* keeps a receive's peek, copy-out and consume together */
    char          path[UNIX_PATH_MAX];  /* bound path (listeners) */
    struct vnode *bound_vnode;          /* socket file created by bind (referenced), NULL for abstract names */
    struct unix_sock *bound_next;       /* chain in the socket-file hash table (unix_socket.c) */

    /* RX ring — data sent TO this endpoint */
    uint8_t      *rx_buf;               /* one page, UNIX_BUF_SZ bytes */
    volatile uint32_t rx_head, rx_tail;

    /* Connected peer (both directions use each other's rx_buf) */
    struct unix_sock *peer;

    /* Accept queue — only used by listening sockets */
    struct unix_sock *accept_q[UNIX_ACCEPT_Q];
    volatile int  aq_head, aq_tail;

    /* Open files received with SCM_RIGHTS, each tied to the message that carried it */
    unix_passed_file_t passed[UNIX_PASSED_FILES_MAX];
    int               passed_head, passed_count;
    uint64_t          queued_total;     /* stream position of rx_tail: bytes ever pushed */
    uint64_t          received_total;   /* stream position of rx_head: bytes ever popped */
    struct ucred      peer_credentials; /* SO_PEERCRED: the peer at connect, the owner itself once listening */
    int               has_peer_credentials;
    int               pass_credentials; /* SO_PASSCRED */
    struct ucred      sender_credentials;   /* SCM_CREDENTIALS of the data written last into rx_buf */
    int               write_shutdown;   /* shutdown(SHUT_WR): the peer reads end-of-file */
    linux_wait_queue_t queue;           /* data, room, connections or a state change on this endpoint */
    struct unix_sock *next_socket;      /* list of live sockets searched by unix_sock_find */
    struct unix_sock *previous_socket;
} unix_sock_t;

/* Allocate an endpoint (zeroed, unbound, one reference); NULL when memory is exhausted. */
unix_sock_t *unix_sock_alloc(void);
/* Drops a reference; the last one frees the endpoint and closes the files still queued on it. */
void         unix_sock_put(unix_sock_t *socket);

/* Listening socket with an abstract name by path, with a reference; NULL if none. */
unix_sock_t *unix_sock_find(const char *path);
/* Names socket with an abstract path unless a listener already has it: -EADDRINUSE. */
int          unix_sock_name_abstract(unix_sock_t *socket, const char *path);
/* Binds socket to its socket file: takes over the caller's vnode reference. */
void         unix_sock_bind_file(unix_sock_t *socket, struct vnode *vnode);
/* Listening socket bound to the socket file vnode, with a reference; NULL if none. */
unix_sock_t *unix_sock_find_bound(const struct vnode *vnode);

/* Bytes a receive may take: it ends with the first message that carries files, like a Linux skb with SCM_RIGHTS. */
uint32_t unix_receive_limit(const unix_sock_t *socket, uint32_t length);
/* Files of the first queued message if a read up to stream position read_end reached it, else 0. */
int      unix_passed_ready(const unix_sock_t *socket, uint64_t read_end);
/* Dequeues the oldest passed file; the caller owns its reference. */
struct open_file *unix_passed_take(unix_sock_t *socket);

/* Connects two fresh endpoints through one new connection; -ENOMEM without memory. */
int  unix_connection_pair(unix_sock_t *first, unix_sock_t *second);
/* The connection mutex; no-ops for a socket that never connected. */
void unix_sock_lock(unix_sock_t *socket);
void unix_sock_unlock(unix_sock_t *socket);
sock_state_t unix_sock_state(const unix_sock_t *socket);
/* Under the connection mutex, the peer loses this end and is woken (release and pending accepts). */
void unix_sock_detach(unix_sock_t *socket);

/* Wakes the endpoint's waiters. */
void unix_sock_wake(unix_sock_t *socket, int events);
/* Ring buffer: push wakes the receiver (POLLIN), pop wakes the sender (POLLOUT); both return bytes moved. */
int  unix_rx_push(unix_sock_t *socket, const uint8_t *data, uint32_t length);
int  unix_rx_pop(unix_sock_t *socket, uint8_t *buffer, uint32_t length);
