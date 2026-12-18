/* kernel/net/tcp/congestion/tcp_cubic.h — CUBIC congestion avoidance (RFC 9438) in bytes and milliseconds (see docs/kernel/network-stack.md, "TCP"). */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t maximum_window;      // W_max, 0 = no congestion event yet
    uint32_t prior_window;        // cwnd_prior: cwnd before the last reduction
    uint32_t period;              // K in milliseconds
    uint64_t estimated_window;    // W_est (Reno-friendly region)
    uint64_t epoch_start;         // t_epoch, 0 = the next congestion avoidance ACK starts an epoch
    uint64_t growth_remainder, estimate_remainder;   // fractions of a byte carried between ACKs (numerators over cwnd)
    int      after_timeout;       // the next epoch starts with K = 0 and W_max = cwnd (RFC 9438 4.8)
} tcp_cubic_t;

typedef struct {
    uint32_t congestion_window, mss, smoothed_rtt;   // bytes, bytes, milliseconds
    uint64_t now;                                    // milliseconds
} tcp_cubic_state_t;

/* Congestion avoidance on an ACK of acknowledged new bytes; returns the new cwnd. */
uint32_t tcp_cubic_avoid(tcp_cubic_t *cubic, const tcp_cubic_state_t *state, uint32_t acknowledged);
/* A congestion event (RFC 9438 4.6, 4.7): returns the new ssthresh. */
uint32_t tcp_cubic_reduce(tcp_cubic_t *cubic, uint32_t congestion_window, uint32_t flight_size, uint32_t mss);
/* A retransmission timeout after tcp_cubic_reduce (RFC 9438 4.8). */
void tcp_cubic_timeout(tcp_cubic_t *cubic);
/* cwnd stopped growing (application limited): the next epoch must not count the idle time. */
void tcp_cubic_restart(tcp_cubic_t *cubic);
