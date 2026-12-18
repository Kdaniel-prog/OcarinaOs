/* kernel/net/tcp/tcp_ranges.c — sorted sets of disjoint sequence ranges, binary searched (see docs/kernel/network-stack.md, "TCP"). */
#include "tcp_ranges.h"
#include "net/core/net.h"
#include "mm/heap/heap.h"

static int before(uint32_t first, uint32_t second) { return (int32_t)(first - second) < 0; }

/* Moves the ranges from index from to the end of the set so that they start at index to. */
static void shift_ranges(tcp_range_set_t *set, uint32_t to, uint32_t from) {
    uint32_t moved = set->count - from;
    if (to < from) for (uint32_t index = 0; index < moved; index++) set->ranges[to + index] = set->ranges[from + index];
    else for (uint32_t index = moved; index > 0; index--) set->ranges[to + index - 1] = set->ranges[from + index - 1];
}

/* Index of the first range whose end is after sequence (or at it, when touching counts). */
static uint32_t first_ending_after(const tcp_range_set_t *set, uint32_t sequence, int touching) {
    uint32_t low = 0, high = set->count;
    while (low < high) {
        uint32_t middle = (low + high) / 2;
        uint32_t end = set->ranges[middle].end;
        if (before(end, sequence) || (!touching && end == sequence)) low = middle + 1;
        else high = middle;
    }
    return low;
}

const tcp_range_t *tcp_range_insert(tcp_range_set_t **set_pointer, uint32_t start, uint32_t end) {
    if (!*set_pointer) {
        *set_pointer = kmalloc(sizeof(tcp_range_set_t));
        if (!*set_pointer) return NULL;
        (*set_pointer)->count = 0;
    }
    tcp_range_set_t *set = *set_pointer;
    uint32_t first = first_ending_after(set, start, 1), last = first;
    while (last < set->count && !before(end, set->ranges[last].start)) {
        if (before(set->ranges[last].start, start)) start = set->ranges[last].start;
        if (before(end, set->ranges[last].end)) end = set->ranges[last].end;
        last++;
    }
    if (first == last) {
        if (set->count == TCP_RANGE_LIMIT) return NULL;
        shift_ranges(set, first + 1, first);
        set->count++;
    } else if (last > first + 1) {
        shift_ranges(set, first + 1, last);
        set->count -= last - first - 1;
    }
    set->ranges[first] = (tcp_range_t){ start, end };
    return &set->ranges[first];
}

void tcp_range_clear(tcp_range_set_t **set) {
    kfree(*set);
    *set = NULL;
}

void tcp_range_remove_below(tcp_range_set_t **set_pointer, uint32_t sequence) {
    tcp_range_set_t *set = *set_pointer;
    if (!set) return;
    uint32_t first = first_ending_after(set, sequence, 0);
    shift_ranges(set, 0, first);
    set->count -= first;
    if (set->count && before(set->ranges[0].start, sequence)) set->ranges[0].start = sequence;
    if (!set->count) tcp_range_clear(set_pointer);
}

const tcp_range_t *tcp_range_after(const tcp_range_set_t *set, uint32_t sequence) {
    if (!set) return NULL;
    uint32_t index = first_ending_after(set, sequence, 0);
    return index < set->count ? &set->ranges[index] : NULL;
}

const tcp_range_t *tcp_range_find(const tcp_range_set_t *set, uint32_t sequence) {
    const tcp_range_t *range = tcp_range_after(set, sequence);
    return range && !before(sequence, range->start) ? range : NULL;
}

uint32_t tcp_range_covered(const tcp_range_set_t *set, uint32_t start, uint32_t end) {
    if (!set || !before(start, end)) return 0;
    uint32_t covered = 0;
    for (uint32_t index = first_ending_after(set, start, 0); index < set->count && before(set->ranges[index].start, end); index++) {
        uint32_t from = before(set->ranges[index].start, start) ? start : set->ranges[index].start;
        uint32_t to = before(end, set->ranges[index].end) ? end : set->ranges[index].end;
        covered += to - from;
    }
    return covered;
}
