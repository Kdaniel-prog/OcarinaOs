/* kernel/net/tcp/recovery/tcp_rack.h — RACK time-based loss detection, RFC 8985 (see docs/kernel/network-stack.md, "TCP"). */
#pragma once
#include <stdint.h>
#include "net/tcp/tcp_ranges.h"

typedef struct tcp_transmission tcp_transmission_t;

/* Times are in microseconds. Records exist only while data is in flight, so an idle connection holds no memory. */
typedef struct {
    tcp_transmission_t *records;          // ring of transmitted segments in sequence order
    uint32_t            capacity, head, count;
    uint32_t            time_oldest, time_newest;   // undelivered records in send order (Linux tsorted_sent_queue)
    uint32_t            sacked_count;       // delivered records still above the cumulative acknowledgment
    uint64_t            rack_sent;          // RACK.xmit_ts: send time of the most recently sent delivered segment
    uint32_t            rack_end;           // RACK.end_seq
    uint32_t            rack_rtt;           // RACK.rtt
    uint32_t            minimum_rtt;        // 0 until the first unambiguous sample
    uint64_t            minimum_rtt_time;
    uint32_t            highest_delivered;  // RACK.fack
    uint32_t            lost_end;           // end of the highest first transmission found lost
    int                 reordering_seen;
} tcp_rack_t;

/* A segment covering [start, end) left; sequence space already recorded counts as a retransmission. */
void     tcp_rack_transmitted(tcp_rack_t *rack, uint32_t start, uint32_t end, uint64_t now);
/* The cumulative acknowledgment reached acknowledgment: segments below it are delivered and forgotten. */
void     tcp_rack_acknowledged(tcp_rack_t *rack, uint32_t acknowledgment, uint64_t now);
/* A SACK block: segments inside [start, end) are delivered. */
void     tcp_rack_sacked(tcp_rack_t *rack, uint32_t start, uint32_t end, uint64_t now);
/* RACK.reo_wnd (RFC 8985 6.2 step 4); smoothed_rtt in microseconds. */
uint32_t tcp_rack_reorder_window(const tcp_rack_t *rack, int in_recovery, uint32_t smoothed_rtt);
/* Marks lost every segment sent long enough before the newest delivered one; returns microseconds until the next may be (0 = none). */
uint32_t tcp_rack_detect_losses(tcp_rack_t *rack, uint64_t now, uint32_t reorder_window);
/* The oldest retransmission found lost again, which recovery must resend; 0 when there is none. */
int      tcp_rack_lost_retransmission(const tcp_rack_t *rack, tcp_range_t *range);
/* The highest-sequence segment sent, for a tail loss probe; 0 when nothing is in flight. */
int      tcp_rack_last_transmission(const tcp_rack_t *rack, tcp_range_t *range);
void     tcp_rack_free(tcp_rack_t *rack);
