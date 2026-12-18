/* kernel/mm/reclaim/overcommit.c — commit accounting like Linux: heuristic, always and never modes. */
#include "overcommit.h"
#include "mm/physical/pmm.h"
#include "mm/reclaim/swap/swap.h"

#define PERCENT 100

int64_t overcommit_memory = OVERCOMMIT_GUESS;
int64_t overcommit_ratio = 50;

static int64_t committed_pages;

uint64_t commit_limit_pages(void) {
    return swap_total_pages() + pmm_total_pages() * (uint64_t)overcommit_ratio / PERCENT;
}

uint64_t commit_committed_pages(void) {
    int64_t pages = __atomic_load_n(&committed_pages, __ATOMIC_RELAXED);
    return pages > 0 ? (uint64_t)pages : 0;
}

/* Guess refuses only one request larger than RAM + swap; never keeps Committed_AS under CommitLimit. */
int commit_allowed(uint64_t pages) {
    if (overcommit_memory == OVERCOMMIT_ALWAYS) return 1;
    if (overcommit_memory == OVERCOMMIT_GUESS) return pages <= pmm_total_pages() + swap_total_pages();
    return commit_committed_pages() + pages <= commit_limit_pages();
}

void commit_add(int64_t pages) {
    __atomic_add_fetch(&committed_pages, pages, __ATOMIC_RELAXED);
}
