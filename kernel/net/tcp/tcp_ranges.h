/* kernel/net/tcp/tcp_ranges.h — sorted sets of disjoint sequence ranges for SACK (see docs/kernel/network-stack.md, "TCP"). */
#pragma once
#include <stdint.h>

#define TCP_RANGE_LIMIT 64

typedef struct { uint32_t start, end; } tcp_range_t;   // [start, end) in sequence space

/* Allocated on first insert and freed when it empties, so an idle or loss-free connection holds no memory. */
typedef struct {
    tcp_range_t ranges[TCP_RANGE_LIMIT];
    uint32_t    count;
} tcp_range_set_t;

/* Adds [start, end), merging neighbours; returns the merged range or NULL when the set is full or memory is short. */
const tcp_range_t *tcp_range_insert(tcp_range_set_t **set, uint32_t start, uint32_t end);
/* Forgets everything before sequence (a cumulative acknowledgment or delivered data). */
void tcp_range_remove_below(tcp_range_set_t **set, uint32_t sequence);
void tcp_range_clear(tcp_range_set_t **set);
/* The range holding sequence, or NULL. */
const tcp_range_t *tcp_range_find(const tcp_range_set_t *set, uint32_t sequence);
/* The first range ending after sequence, or NULL. */
const tcp_range_t *tcp_range_after(const tcp_range_set_t *set, uint32_t sequence);
/* Bytes of [start, end) the set covers. */
uint32_t tcp_range_covered(const tcp_range_set_t *set, uint32_t start, uint32_t end);
static inline uint32_t tcp_range_count(const tcp_range_set_t *set) { return set ? set->count : 0; }
