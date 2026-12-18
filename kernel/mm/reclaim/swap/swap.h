/* kernel/mm/reclaim/swap/swap.h — swap areas, slots and the swap cache (see docs/kernel/memory.md, "Swap"). */
#pragma once
#include <stdint.h>
#include "lib/text/text.h"

#define SWAP_AREA_MAXIMUM      32          /* Linux MAX_SWAPFILES; area numbers fit in 5 PTE bits */
#define SWAP_READAHEAD_PAGES   8           /* pages read with one request at most (Linux page-cluster 3) */

/* A swap entry names (area, slot); slot 0 is the area's header, so 0 is never an entry. */
typedef uint64_t swap_entry_t;
#define SWAP_ENTRY_SLOT_BITS   40
#define SWAP_ENTRY(area, slot) (((uint64_t)(area) << SWAP_ENTRY_SLOT_BITS) | (slot))
#define SWAP_ENTRY_AREA(entry) ((uint32_t)((entry) >> SWAP_ENTRY_SLOT_BITS))
#define SWAP_ENTRY_SLOT(entry) ((entry) & ((1ULL << SWAP_ENTRY_SLOT_BITS) - 1))

/* A swapped-out page's PTE: not present, marker bit 11, area in bits 1-5, slot from bit 12. */
#define SWAP_PTE_MARKER        (1ULL << 11)
#define SWAP_PTE_AREA_SHIFT    1
#define SWAP_PTE_AREA_MASK     0x1FULL
#define SWAP_PTE_SLOT_SHIFT    12

static inline int swap_pte_is_entry(uint64_t pte) { return (pte & (1ULL | SWAP_PTE_MARKER)) == SWAP_PTE_MARKER; }
static inline uint64_t swap_entry_to_pte(swap_entry_t entry) {
    return SWAP_PTE_MARKER | (uint64_t)SWAP_ENTRY_AREA(entry) << SWAP_PTE_AREA_SHIFT | SWAP_ENTRY_SLOT(entry) << SWAP_PTE_SLOT_SHIFT;
}
static inline swap_entry_t swap_entry_from_pte(uint64_t pte) {
    return SWAP_ENTRY((pte >> SWAP_PTE_AREA_SHIFT) & SWAP_PTE_AREA_MASK, pte >> SWAP_PTE_SLOT_SHIFT);
}

typedef struct swap_area swap_area_t;

/* Where an area keeps its pages: zram compresses them in RAM, a disk area writes encrypted sectors. */
typedef struct swap_backend {
    const char *type;                      /* /proc/swaps Type */
    uint32_t    slot_bytes;                /* per-slot state, see swap_backend_slot */
    int         sleeps;                    /* disk I/O: pages under write stay in the swap cache, reads use readahead */
    int       (*write)(swap_area_t *area, uint64_t slot, const void *page);
    /* Reads count consecutive slots into pages[]. */
    int       (*read)(swap_area_t *area, uint64_t slot, void *const *pages, uint32_t count);
    void      (*release)(swap_area_t *area, uint64_t slot);   /* optional */
    void      (*destroy)(swap_area_t *area);
} swap_backend_t;

typedef struct {
    const char           *name;            /* /proc/swaps Filename, also the swapoff key */
    const swap_backend_t *backend;
    void                 *backend_data;
    uint64_t              slot_count;      /* slots 1 .. slot_count - 1 hold pages */
    int32_t               priority;        /* SWAP_PRIORITY_NONE: below every area added before */
    const uint32_t       *bad_slots;       /* never used (the SWAPSPACE2 bad-page list) */
    uint32_t              bad_count;
} swap_area_description_t;

#define SWAP_PRIORITY_NONE INT32_MIN

/* ── Areas ── */
/* Area number, or -ENOMEM / -EBUSY (name in use or SWAP_AREA_MAXIMUM areas). */
int      swap_area_add(const swap_area_description_t *description);
/* swapoff: the area takes no new pages; NULL when no area has this name. */
swap_area_t *swap_area_deactivate(const char *name);
uint32_t swap_area_index(const swap_area_t *area);
uint64_t swap_area_used_slots(const swap_area_t *area);
/* Gives a deactivated area back to allocation (a failed swapoff). */
void     swap_area_reactivate(swap_area_t *area);
/* Frees a deactivated area once no entry refers to it; -EBUSY while writes are still in flight. */
int      swap_area_remove(swap_area_t *area);
void    *swap_backend_slot(swap_area_t *area, uint64_t slot);
void    *swap_backend_data(const swap_area_t *area);

/* ── Slots: one reference per PTE holding the entry ── */
/* Highest priority first, equal priorities in turn; 0 when every area is full. */
swap_entry_t swap_allocate(void);
int      swap_space_available(void);
/* Another PTE refers to the entry (fork). */
void     swap_duplicate(swap_entry_t entry);
void     swap_free(swap_entry_t entry);

/* ── Memory cgroups: a swap slot is charged to the cgroup of the page it holds ── */
typedef struct swap_owner_hooks {
    int  (*reserve)(uint32_t owner);   /* a slot for a page of owner: 1 granted and charged, 0 refused (memory.swap.max) */
    void (*release)(uint32_t owner);   /* the slot charged to owner is free again */
} swap_owner_hooks_t;
void swap_set_owner_hooks(const swap_owner_hooks_t *hooks);
/* Asks for a slot for a page of owner (PAGE_OWNER_NONE always passes); swap_owner_release gives an unused grant back. */
int  swap_owner_reserve(uint32_t owner);
void swap_owner_release(uint32_t owner);
/* Records that the slot of entry holds a page of owner, so freeing the slot releases the charge. */
void swap_slot_owner_set(swap_entry_t entry, uint32_t owner);

/* ── Swap-out and swap-in ── */
/* Step 1 of swap-out, before the PTE changes: the swap cache keeps physical (one reference) until it is written. */
int      swap_cache_add(swap_entry_t entry, uint64_t physical);
/* Step 2, after the TLB flush: writes the page and drops it from the cache; a failed write keeps it cached. */
void     swap_write_out(swap_entry_t entry);
/* A page with the entry's contents for the caller (one reference), 0 when out of memory or on an I/O error. */
uint64_t swap_in(swap_entry_t entry);

/* ── Totals ── */
uint64_t swap_total_pages(void);
uint64_t swap_free_pages(void);
uint64_t swap_cached_pages(void);
/* The /proc/swaps text. */
uint64_t swap_format_areas(text_t *text);
