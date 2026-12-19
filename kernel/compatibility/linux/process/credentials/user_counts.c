#include "user_counts.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/cpu/spinlock.h"
#include "mm/heap/heap.h"

#define BUCKET_COUNT 64
#define NO_LIMIT     UINT64_MAX

typedef struct user_counts {
    uint32_t            uid;
    uint64_t            threads, signals;
    struct user_counts *next;
} user_counts_t;

typedef enum { COUNT_THREADS, COUNT_SIGNALS } count_kind_t;

/* Lock-free signal senders charge here as well as fork and exit under the kernel lock; never held across kmalloc or kfree. */
static spinlock_t     counts_lock = SPINLOCK_INITIALIZER;
static user_counts_t *buckets[BUCKET_COUNT];

static user_counts_t **bucket_of(uint32_t uid) { return &buckets[(uid * 2654435761u) >> 26 & (BUCKET_COUNT - 1)]; }

static uint64_t *count_of(user_counts_t *counts, count_kind_t kind) {
    return kind == COUNT_THREADS ? &counts->threads : &counts->signals;
}

static user_counts_t *find(uint32_t uid) {
    for (user_counts_t *counts = *bucket_of(uid); counts; counts = counts->next)
        if (counts->uid == uid) return counts;
    return NULL;
}

static void insert(user_counts_t *counts, uint32_t uid) {
    user_counts_t **bucket = bucket_of(uid);
    *counts = (user_counts_t){ .uid = uid, .next = *bucket };
    *bucket = counts;
}

/* A user with nothing counted costs no memory: the entry is unlinked and returned for the caller to free after unlocking. */
static user_counts_t *idle_unlink(user_counts_t *counts) {
    if (counts->threads || counts->signals) return NULL;
    for (user_counts_t **link = bucket_of(counts->uid); *link; link = &(*link)->next) {
        if (*link != counts) continue;
        *link = counts->next;
        return counts;
    }
    return NULL;
}

/* One more of kind for uid below limit; a missing entry is allocated outside the lock and the lookup repeated. */
static int charge(uint32_t uid, count_kind_t kind, uint64_t limit) {
    user_counts_t *spare = NULL;
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&counts_lock);
        user_counts_t *counts = find(uid), *idle = NULL;
        if (!counts && spare) { insert(spare, uid); counts = spare; spare = NULL; }
        int result = counts && *count_of(counts, kind) >= limit ? -EAGAIN : 0;
        if (counts && result == 0) (*count_of(counts, kind))++;
        if (counts && result < 0) idle = idle_unlink(counts);
        spinlock_release_restore(&counts_lock, flags);
        if (counts) { kfree(spare); kfree(idle); return result; }
        spare = kmalloc(sizeof(user_counts_t));
        if (!spare) return -ENOMEM;
    }
}

static void uncharge(uint32_t uid, count_kind_t kind) {
    uint64_t flags = spinlock_acquire_save(&counts_lock);
    user_counts_t *counts = find(uid), *idle = NULL;
    if (counts && *count_of(counts, kind)) {
        (*count_of(counts, kind))--;
        idle = idle_unlink(counts);
    }
    spinlock_release_restore(&counts_lock, flags);
    kfree(idle);
}

int user_threads_charge(uint32_t uid) { return charge(uid, COUNT_THREADS, NO_LIMIT); }

void user_threads_uncharge(uint32_t uid) { uncharge(uid, COUNT_THREADS); }

int user_threads_at_least(uint32_t uid, uint64_t count) {
    uint64_t flags = spinlock_acquire_save(&counts_lock);
    const user_counts_t *counts = find(uid);
    int result = counts && counts->threads >= count;
    spinlock_release_restore(&counts_lock, flags);
    return result;
}

int user_signals_charge(uint32_t uid, uint64_t limit, int override) {
    return charge(uid, COUNT_SIGNALS, override ? NO_LIMIT : limit);
}

void user_signals_uncharge(uint32_t uid) { uncharge(uid, COUNT_SIGNALS); }
