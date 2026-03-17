#pragma once
/*
 * kernel/net/tcpip.h — OcarinaOs minimal TCP/IP stack
 *
 * Network: QEMU SLIRP 10.0.2.0/24
 *   Our IP : 10.0.2.15
 *   Gateway: 10.0.2.2  (also DHCP server)
 *   DNS    : 10.0.2.3
 */
#include <stdint.h>

/* ── Lifecycle ──────────────────────────────────────────────────────────── */

/*
 * net_init()
 *   Init e1000 DMA rings, resolve gateway MAC via ARP.
 *   Must be called after lan_init().  Returns 0 on success.
 */
int  net_init(void);

/*
 * net_tick()
 *   Poll the RX ring for incoming frames and dispatch them.
 *   Call once per event-loop iteration (non-blocking).
 */
void net_tick(void);

/* ── DNS ────────────────────────────────────────────────────────────────── */

/*
 * net_dns_lookup(hostname, ip_out)
 *   Resolve hostname to IPv4.  ip_out must point to a 4-byte array.
 *   Blocks (polls) up to ~3 seconds.  Returns 0 on success, -1 on failure.
 */
int  net_dns_lookup(const char *hostname, uint8_t ip_out[4]);

/* ── TCP ────────────────────────────────────────────────────────────────── */

/*
 * net_tcp_connect(dst_ip, dst_port)
 *   Start TCP three-way handshake.  Blocks until ESTABLISHED or timeout.
 *   Only ONE connection at a time is supported.
 *   Returns 0 on success, -1 on failure.
 */
int  net_tcp_connect(const uint8_t dst_ip[4], uint16_t dst_port);

/*
 * net_tcp_send(data, len)
 *   Send data on the open TCP connection.  Returns 0 or -1.
 */
int  net_tcp_send(const uint8_t *data, int len);

/*
 * net_tcp_recv(buf, max, timeout_ms)
 *   Receive data.  Polls until at least 1 byte arrives or timeout_ms elapses.
 *   Returns bytes received (0 = timeout / closed, -1 = error).
 */
int  net_tcp_recv(uint8_t *buf, int max, int timeout_ms);

/*
 * net_tcp_close()
 *   Send FIN and tear down the connection.
 */
void net_tcp_close(void);

/* ── HTTP ───────────────────────────────────────────────────────────────── */

/*
 * net_http_get(host, path, buf, max)
 *   Resolve host, connect, send HTTP/1.0 GET, return response body.
 *   Returns body length on success, -1 on failure.
 */
int  net_http_get(const char *host, const char *path, char *buf, int max);

/* ── Misc ───────────────────────────────────────────────────────────────── */
int  net_ready(void);   /* 1 if net_init() succeeded */
