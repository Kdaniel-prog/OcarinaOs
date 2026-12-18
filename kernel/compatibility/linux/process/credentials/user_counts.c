#include "user_counts.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define BUCKET_COUNT 64

typedef struct user_counts {
    uint32_t            uid;
    uint64_t            threads, signals;
    struct user_counts *next;
} user_counts_t;

static user_counts_t *buckets[BUCKET_COUNT];

static user_counts_t **bucket_of(uint32_t uid) { return &buckets[(uid * 2654435761u) >> 26 & (BUCKET_COUNT - 1)]; }

static user_counts_t *find(uint32_t uid) {
    for (user_counts_t *counts = *bucket_of(uid); counts; counts = counts->next)
        if (counts->uid == uid) return counts;
    return NULL;
}

static user_counts_t *find_or_create(uint32_t uid) {
    user_counts_t *counts = find(uid);
    if (counts) return counts;
    counts = kmalloc(sizeof(user_counts_t));
    if (!counts) return NULL;
    user_counts_t **bucket = bucket_of(uid);
    *counts = (user_counts_t){ .uid = uid, .next = *bucket };
    *bucket = counts;
    return counts;
}

/* A user with nothing counted costs no memory. */
static void free_if_idle(user_counts_t *counts) {
    if (counts->threads || counts->signals) return;
    for (user_counts_t **link = bucket_of(counts->uid); *link; link = &(*link)->next) {
        if (*link != counts) continue;
        *link = counts->next;
        kfree(counts);
        return;
    }
}

int user_threads_charge(uint32_t uid) {
    user_counts_t *counts = find_or_create(uid);
    if (!counts) return -ENOMEM;
    counts->threads++;
    return 0;
}

void user_threads_uncharge(uint32_t uid) {
    user_counts_t *counts = find(uid);
    if (!counts || !counts->threads) return;
    counts->threads--;
    free_if_idle(counts);
}

int user_threads_at_least(uint32_t uid, uint64_t count) {
    const user_counts_t *counts = find(uid);
    return counts && counts->threads >= count;
}

int user_signals_charge(uint32_t uid, uint64_t limit, int override) {
    user_counts_t *counts = find_or_create(uid);
    if (!counts) return -ENOMEM;
    if (!override && counts->signals >= limit) { free_if_idle(counts); return -EAGAIN; }
    counts->signals++;
    return 0;
}

void user_signals_uncharge(uint32_t uid) {
    user_counts_t *counts = find(uid);
    if (!counts || !counts->signals) return;
    counts->signals--;
    free_if_idle(counts);
}
