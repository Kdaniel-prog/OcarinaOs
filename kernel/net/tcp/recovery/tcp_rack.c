/* kernel/net/tcp/recovery/tcp_rack.c — RACK loss detection (RFC 8985 6), as Linux net/ipv4/tcp_recovery.c (see docs/kernel/network-stack.md, "TCP"). */
#include "tcp_rack.h"
#include "mm/heap/heap.h"

#define RACK_NONE                  0xFFFFFFFFu
#define RACK_INITIAL_RECORDS       16
#define RACK_RECORDS_MAXIMUM       16384      // beyond it a segment is not tracked and only RFC 6675 and the RTO see its loss
#define RACK_DUPLICATE_THRESHOLD   3
#define RACK_MINIMUM_RTT_WINDOW    300000000  // Linux tcp_min_rtt_wlen: 300 s
#define RACK_REORDER_FRACTION      4          // reo_wnd = min_rtt / 4

struct tcp_transmission {
    uint32_t start, end;
    uint64_t sent;
    uint32_t time_previous, time_next;
    uint8_t  retransmitted, delivered, lost;
};

static int before(uint32_t first, uint32_t second) { return (int32_t)(first - second) < 0; }

static uint32_t slot_of(const tcp_rack_t *rack, uint32_t index) { return (rack->head + index) % rack->capacity; }

static tcp_transmission_t *record_at(const tcp_rack_t *rack, uint32_t index) { return &rack->records[slot_of(rack, index)]; }

/* RFC 8985 6.2: whether the first transmission went out after the second one. */
static int sent_after(const tcp_transmission_t *first, uint64_t sent, uint32_t end) {
    return first->sent > sent || (first->sent == sent && before(end, first->end));
}

/* ── Send-time list ── */

static void time_unlink(tcp_rack_t *rack, uint32_t slot) {
    tcp_transmission_t *record = &rack->records[slot];
    if (record->time_previous != RACK_NONE) rack->records[record->time_previous].time_next = record->time_next;
    else rack->time_oldest = record->time_next;
    if (record->time_next != RACK_NONE) rack->records[record->time_next].time_previous = record->time_previous;
    else rack->time_newest = record->time_previous;
}

static void time_append(tcp_rack_t *rack, uint32_t slot) {
    tcp_transmission_t *record = &rack->records[slot];
    record->time_previous = rack->time_newest;
    record->time_next = RACK_NONE;
    if (rack->time_newest != RACK_NONE) rack->records[rack->time_newest].time_next = slot;
    else rack->time_oldest = slot;
    rack->time_newest = slot;
}

/* ── Sequence-ordered ring ── */

static uint32_t remap_slot(uint32_t slot, uint32_t head, uint32_t capacity) {
    return slot == RACK_NONE ? RACK_NONE : (slot + capacity - head) % capacity;
}

/* Doubles the ring, moving the oldest record to slot 0 and renumbering the send-time links. */
static int ring_grow(tcp_rack_t *rack) {
    uint32_t capacity = rack->capacity ? rack->capacity * 2 : RACK_INITIAL_RECORDS;
    if (capacity > RACK_RECORDS_MAXIMUM) return 0;
    tcp_transmission_t *records = kmalloc(capacity * sizeof(tcp_transmission_t));
    if (!records) return 0;
    for (uint32_t index = 0; index < rack->count; index++) {
        records[index] = *record_at(rack, index);
        records[index].time_previous = remap_slot(records[index].time_previous, rack->head, rack->capacity);
        records[index].time_next = remap_slot(records[index].time_next, rack->head, rack->capacity);
    }
    if (rack->count) {
        rack->time_oldest = remap_slot(rack->time_oldest, rack->head, rack->capacity);
        rack->time_newest = remap_slot(rack->time_newest, rack->head, rack->capacity);
    }
    kfree(rack->records);
    rack->records = records;
    rack->capacity = capacity;
    rack->head = 0;
    return 1;
}

static void record_append(tcp_rack_t *rack, uint32_t start, uint32_t end, uint64_t now) {
    if (!rack->count) rack->time_oldest = rack->time_newest = RACK_NONE;
    if (rack->count == rack->capacity && !ring_grow(rack)) return;
    uint32_t slot = slot_of(rack, rack->count++);
    rack->records[slot] = (tcp_transmission_t){ .start = start, .end = end, .sent = now };
    time_append(rack, slot);
}

/* The memory goes back once nothing is in flight. */
static void record_remove_oldest(tcp_rack_t *rack) {
    tcp_transmission_t *record = record_at(rack, 0);
    if (record->delivered) rack->sacked_count--;
    else time_unlink(rack, rack->head);
    rack->head = (rack->head + 1) % rack->capacity;
    if (--rack->count) return;
    kfree(rack->records);
    rack->records = NULL;
    rack->capacity = rack->head = 0;
}

/* Index of the first record ending after sequence: a binary search, the records being sorted and disjoint. */
static uint32_t first_ending_after(const tcp_rack_t *rack, uint32_t sequence) {
    uint32_t low = 0, high = rack->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (before(sequence, record_at(rack, middle)->end)) high = middle;
        else low = middle + 1;
    }
    return low;
}

/* ── RFC 8985 6.2 steps 2 and 3 ── */

static void minimum_rtt_update(tcp_rack_t *rack, uint32_t rtt, uint64_t now) {
    if (rack->minimum_rtt && rtt >= rack->minimum_rtt && now - rack->minimum_rtt_time < RACK_MINIMUM_RTT_WINDOW) return;
    rack->minimum_rtt = rtt ? rtt : 1;
    rack->minimum_rtt_time = now;
}

/* A retransmission delivered sooner than the minimum RTT was the original's ACK, so it cannot time anything. */
static void record_delivered(tcp_rack_t *rack, const tcp_transmission_t *record, uint64_t now) {
    uint32_t rtt = (uint32_t)(now - record->sent);
    if (record->retransmitted && (!rack->minimum_rtt || rtt < rack->minimum_rtt)) return;
    if (!record->retransmitted) {
        minimum_rtt_update(rack, rtt, now);
        if (before(record->end, rack->highest_delivered)) rack->reordering_seen = 1;
    }
    if (!rack->rack_sent || sent_after(record, rack->rack_sent, rack->rack_end)) {
        rack->rack_sent = record->sent;
        rack->rack_end = record->end;
        rack->rack_rtt = rtt;
    }
    if (!rack->highest_delivered || before(rack->highest_delivered, record->end)) rack->highest_delivered = record->end;
}

/* ── Interface ── */

/* A retransmission marks every record it overlaps as resent now: a partly resent segment then waits a full RTT again. */
void tcp_rack_transmitted(tcp_rack_t *rack, uint32_t start, uint32_t end, uint64_t now) {
    if (rack->count) {
        uint32_t newest_end = record_at(rack, rack->count - 1)->end;
        for (uint32_t index = first_ending_after(rack, start); index < rack->count && before(record_at(rack, index)->start, end); index++) {
            tcp_transmission_t *record = record_at(rack, index);
            if (record->delivered) continue;
            record->retransmitted = 1;
            record->lost = 0;
            record->sent = now;
            time_unlink(rack, slot_of(rack, index));
            time_append(rack, slot_of(rack, index));
        }
        if (!before(newest_end, end)) return;
        if (before(start, newest_end)) start = newest_end;
    }
    record_append(rack, start, end, now);
}

void tcp_rack_acknowledged(tcp_rack_t *rack, uint32_t acknowledgment, uint64_t now) {
    while (rack->count && !before(acknowledgment, record_at(rack, 0)->end)) {
        tcp_transmission_t *record = record_at(rack, 0);
        if (!record->delivered) record_delivered(rack, record, now);
        record_remove_oldest(rack);
    }
    if (rack->lost_end && !before(acknowledgment, rack->lost_end)) rack->lost_end = 0;
}

void tcp_rack_sacked(tcp_rack_t *rack, uint32_t start, uint32_t end, uint64_t now) {
    for (uint32_t index = first_ending_after(rack, start); index < rack->count && before(record_at(rack, index)->start, end); index++) {
        tcp_transmission_t *record = record_at(rack, index);
        if (record->delivered || before(record->start, start) || before(end, record->end)) continue;
        record_delivered(rack, record, now);
        record->delivered = 1;
        rack->sacked_count++;
        time_unlink(rack, slot_of(rack, index));
    }
}

/* Without reordering seen, recovery or DupThresh SACKed segments mean loss at once (reo_wnd 0). */
uint32_t tcp_rack_reorder_window(const tcp_rack_t *rack, int in_recovery, uint32_t smoothed_rtt) {
    if (!rack->reordering_seen && (in_recovery || rack->sacked_count >= RACK_DUPLICATE_THRESHOLD)) return 0;
    uint32_t window = rack->minimum_rtt / RACK_REORDER_FRACTION;
    return smoothed_rtt && smoothed_rtt < window ? smoothed_rtt : window;
}

/* Walks undelivered segments oldest first and stops at the first one sent after RACK's segment (RFC 8985 6.2 step 5). */
uint32_t tcp_rack_detect_losses(tcp_rack_t *rack, uint64_t now, uint32_t reorder_window) {
    if (!rack->rack_sent || !rack->count) return 0;
    uint32_t wait = 0;
    for (uint32_t slot = rack->time_oldest; slot != RACK_NONE; slot = rack->records[slot].time_next) {
        tcp_transmission_t *record = &rack->records[slot];
        if (!sent_after(&(tcp_transmission_t){ .sent = rack->rack_sent, .end = rack->rack_end }, record->sent, record->end)) break;
        if (record->lost) continue;
        uint64_t deadline = record->sent + rack->rack_rtt + reorder_window;
        if (deadline > now) {
            if (deadline - now > wait) wait = (uint32_t)(deadline - now);
            continue;
        }
        record->lost = 1;
        if (!record->retransmitted && (!rack->lost_end || before(rack->lost_end, record->end))) rack->lost_end = record->end;
    }
    return wait;
}

/* Lost records lead the send-time list, so the walk ends at the first one still in flight. */
int tcp_rack_lost_retransmission(const tcp_rack_t *rack, tcp_range_t *range) {
    if (!rack->count) return 0;
    for (uint32_t slot = rack->time_oldest; slot != RACK_NONE && rack->records[slot].lost; slot = rack->records[slot].time_next) {
        if (!rack->records[slot].retransmitted) continue;
        *range = (tcp_range_t){ rack->records[slot].start, rack->records[slot].end };
        return 1;
    }
    return 0;
}

int tcp_rack_last_transmission(const tcp_rack_t *rack, tcp_range_t *range) {
    if (!rack->count) return 0;
    const tcp_transmission_t *record = record_at(rack, rack->count - 1);
    *range = (tcp_range_t){ record->start, record->end };
    return 1;
}

void tcp_rack_free(tcp_rack_t *rack) {
    kfree(rack->records);
    *rack = (tcp_rack_t){ 0 };
}
