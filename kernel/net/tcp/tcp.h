/*
 * kernel/net/tcp.h — Public TCP API
 * Used by socket.c to implement AF_INET SOCK_STREAM.
 */
#pragma once
#include "net.h"
#include <stdint.h>

struct tcp_pcb;   /* opaque — defined in tcp.c */

/* Initiate a TCP connection to (dst:dport).  Returns PCB in SYN_SENT state.
 * Caller must poll tcp_established() until true or timeout. */
struct tcp_pcb *tcp_connect(ip4_t dst, uint16_t dport);

/* Create a listening PCB on lport. */
struct tcp_pcb *tcp_listen(uint16_t lport);

/* Dequeue one completed connection from listener's backlog.
 * Returns NULL if queue is empty. */
struct tcp_pcb *tcp_accept(struct tcp_pcb *listener);

/* Write data into TX buffer.  Returns bytes queued, -1 on error. */
int  tcp_write(struct tcp_pcb *p, const uint8_t *data, uint32_t len);

/* Read data from RX buffer.  Returns bytes copied (0 = no data). */
int  tcp_read(struct tcp_pcb *p, uint8_t *buf, uint32_t maxlen);

/* Number of bytes available to read. */
int  tcp_rx_available(struct tcp_pcb *p);

/* 1 if the connection is fully ESTABLISHED. */
int  tcp_established(struct tcp_pcb *p);

/* 1 if PCB is in any non-closed, non-failed state. */
int  tcp_connected(struct tcp_pcb *p);

/* notify(context) runs in the network thread after data, a new connection or a state change. */
void tcp_set_notify(struct tcp_pcb *p, void (*notify)(void *context), void *context);

/* Initiate graceful close (FIN). */
void tcp_close(struct tcp_pcb *p);

/* Called by net stack — do not use directly. */
void tcp_init(void);
void tcp_rx(ip4_t src, const uint8_t *seg, uint16_t len);
/* Runs retransmit and TIME_WAIT timers elapsed_ticks forward and sends queued data. */
void tcp_tick(uint32_t elapsed_ticks);
/* Ticks until the earliest running timer fires, 0 = none. */
uint32_t tcp_next_timer_ticks(void);
