/* kernel/net/tcp/tcp.h — TCP (RFC 9293) connections for AF_INET and AF_INET6 stream sockets (see docs/kernel/network-stack.md, "TCP"). */
#pragma once
#include "net/core/net.h"
#include "net/ip/ip.h"
#include "net/ipv4/icmp/icmp.h"

typedef enum {
    TCP_CLOSED, TCP_LISTEN, TCP_SYN_SENT, TCP_SYN_RECEIVED, TCP_ESTABLISHED, TCP_FIN_WAIT_1, TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT, TCP_CLOSING, TCP_LAST_ACK, TCP_TIME_WAIT,
} tcp_state_t;

typedef struct tcp_connection tcp_connection_t;

/* Copies length bytes between a caller buffer (at offset) and kernel memory; returns the bytes copied. */
typedef uint64_t (*tcp_copy_t)(void *context, uint64_t offset, void *kernel_memory, uint64_t length);
/* A caller buffer: copy moves bytes between ring memory and context, starting at offset. */
typedef struct {
    tcp_copy_t copy;
    void      *context;
    uint64_t   offset;
    uint64_t   length;
} tcp_buffer_t;

/* Per-connection settings taken from socket options. */
typedef struct {
    uint32_t receive_buffer;   // bytes the receive queue may hold (SO_RCVBUF)
    uint32_t send_buffer;      // bytes the send queue may hold (SO_SNDBUF)
    uint8_t  time_to_live, type_of_service;
    int      no_delay;         // TCP_NODELAY
    int      cork;             // TCP_CORK
    int      keepalive;        // SO_KEEPALIVE
    uint32_t keepalive_idle_seconds, keepalive_interval_seconds, keepalive_probes;
    uint16_t user_mss;         // TCP_MAXSEG, 0 = path MTU
    int      reuse_address, reuse_port;
    int      bound_interface_index;
    int      linger_abort;     // SO_LINGER with a zero timeout: close sends RST
    int      ipv6;             // AF_INET6 socket
    int      v6only;           // IPV6_V6ONLY
    int      receive_buffer_locked, send_buffer_locked;   // SO_RCVBUF / SO_SNDBUF set: no auto-tuning
} tcp_settings_t;

/* A new CLOSED connection holding one reference for its owner (the socket). */
tcp_connection_t *tcp_connection_create(const tcp_settings_t *settings);
/* Drops the owner's reference; call tcp_close first. */
void tcp_connection_release(tcp_connection_t *connection);
tcp_settings_t *tcp_connection_settings(tcp_connection_t *connection);

int  tcp_bind(tcp_connection_t *connection, const ip6_t *address, uint16_t port);   // port 0 = ephemeral; IPv4 mapped
int  tcp_connect(tcp_connection_t *connection, const ip6_t *address, uint16_t port);
int  tcp_listen(tcp_connection_t *connection, int backlog);
/* The next established connection, with a reference for the caller, or NULL. */
tcp_connection_t *tcp_accept(tcp_connection_t *listener);
/* Readiness changes wake queue (the socket layer's wait queue); NULL detaches the socket. */
void tcp_set_wait_queue(tcp_connection_t *connection, struct linux_wait_queue *queue);
/* Queues up to length bytes; returns the bytes taken (0 = send queue full) or a negative errno. */
int64_t tcp_send(tcp_connection_t *connection, const tcp_buffer_t *buffer);
/* Copies up to length received bytes out; returns the bytes copied (0 = none or end of stream). */
uint64_t tcp_receive_data(tcp_connection_t *connection, const tcp_buffer_t *buffer, int peek);
int  tcp_shutdown(tcp_connection_t *connection, int read, int write);
/* The application closed the socket: FIN (or RST when unread data or SO_LINGER 0), then the connection lives on alone. */
void tcp_close(tcp_connection_t *connection);
/* Applies changed settings (buffer sizes, keepalive, Nagle) to a live connection. */
void tcp_settings_changed(tcp_connection_t *connection);

tcp_state_t tcp_state(const tcp_connection_t *connection);
uint32_t tcp_readable_bytes(const tcp_connection_t *connection);
int  tcp_receive_finished(const tcp_connection_t *connection);   // FIN received or read shut down: reads return 0
int  tcp_send_space(const tcp_connection_t *connection);         // bytes the send queue can take now
uint32_t tcp_send_buffer(const tcp_connection_t *connection);     // send queue limit, auto-tuned unless locked
uint32_t tcp_receive_buffer(const tcp_connection_t *connection);  // receive queue limit, auto-tuned unless locked
struct tcp_info;
void tcp_get_info(const tcp_connection_t *connection, struct tcp_info *info);
int  tcp_send_shut_down(const tcp_connection_t *connection);
int  tcp_accept_pending(const tcp_connection_t *connection);
int  tcp_error(const tcp_connection_t *connection);              // pending positive errno, 0 = none
int  tcp_take_error(tcp_connection_t *connection);
int  tcp_was_connected(const tcp_connection_t *connection);      // reached ESTABLISHED at least once
uint32_t tcp_maximum_segment_size(const tcp_connection_t *connection);
void tcp_local_address(const tcp_connection_t *connection, ip6_t *address, uint16_t *port);
void tcp_remote_address(const tcp_connection_t *connection, ip6_t *address, uint16_t *port);

void tcp_receive(const ip_receive_information_t *information, const uint8_t *segment, uint32_t length);
void tcp_icmp_error(const icmp_transport_error_t *error);
/* Debug knob: percentage of received segments TCP drops on purpose (tests retransmission). */
extern uint32_t tcp_debug_drop_percent;
