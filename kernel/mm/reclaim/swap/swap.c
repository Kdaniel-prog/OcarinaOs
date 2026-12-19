/* kernel/mm/reclaim/swap/swap.c — swap areas: slot clusters per CPU, priorities with round-robin striping, swap cache, readahead. */
#include "swap.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/reclaim/reclaim.h"
#include "mm/reclaim/pressure.h"
#include "hal/cpu/smp/smp.h"
#include "sched/sched.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "lib/memory.h"
#include "lib/locks/sleep_lock.h"
#include "compatibility/linux/linux_uapi.h"

#define CLUSTER_SLOTS         256          /* Linux SWAPFILE_CLUSTER */
#define CLUSTER_NONE          UINT32_MAX
#define SLOT_BAD              UINT32_MAX   /* a bad page of the area: never handed out */
#define COUNT_MAXIMUM         (SLOT_BAD - 1)
#define CACHE_BUCKETS         256
#define CACHE_LIMIT           256          /* clean readahead pages kept at most (1 MiB) */
#define PAGE_WORDS            512
#define KILOBYTES_PER_PAGE    4
#define SWAPS_NAME_WIDTH      40
#define SWAPS_COLUMN_WIDTH    16
#define PRIORITY_FIRST_NONE   (-2)         /* Linux: areas without a priority get -2, -3, ... */
#define REMOVE_WAIT_TICKS     100
#define SWAP_NAME_LENGTH      64
#define HASH_MULTIPLIER       0x9E3779B97F4A7C15ULL
#define HASH_SHIFT            56

typedef enum { CLUSTER_FREE, CLUSTER_PARTIAL, CLUSTER_FULL, CLUSTER_CURRENT } cluster_state_t;
typedef enum { CACHE_CLEAN, CACHE_DIRTY, CACHE_WRITING } cache_state_t;

typedef struct {
    uint32_t *counts;                      /* references per slot, allocated while the cluster has used slots */
    uint32_t *owners;                      /* memory cgroup charged for each slot (page_owner.h), allocated with counts */
    uint8_t  *backend_slots;               /* backend state per slot, allocated with counts */
    uint32_t  used;
    uint32_t  next, previous;              /* free or partial list */
    uint8_t   state;
} swap_cluster_t;

typedef struct {
    uint32_t cluster;                      /* CLUSTER_NONE: take one from the partial or free list */
    uint32_t offset;
} cpu_cluster_t;

struct swap_area {
    swap_area_description_t description;
    char                    name[SWAP_NAME_LENGTH];
    uint32_t                index;
    int                     active;
    uint32_t                writes_in_flight;
    uint32_t                reads_in_flight;
    uint64_t                writes_completed;  /* a readahead that overlapped a write keeps none of its extra pages */
    uint64_t                used_slots;
    uint64_t                usable_slots;
    swap_cluster_t         *clusters;
    uint32_t                cluster_count;
    uint32_t                free_head, partial_head;
    cpu_cluster_t           cpu_clusters[SMP_MAXIMUM_CPUS];
};

typedef struct cache_entry {
    swap_entry_t        entry;
    uint64_t            physical;          /* the cache holds one reference */
    struct cache_entry *hash_next;
    struct cache_entry *older, *newer;     /* FIFO: the oldest clean page goes first */
    uint8_t             state;             /* cache_state_t */
    uint8_t             free_after_write;  /* the last reference went during the write */
} cache_entry_t;

static swap_owner_hooks_t owner_hooks;
static swap_area_t   *areas[SWAP_AREA_MAXIMUM];
static swap_area_t   *by_priority[SWAP_AREA_MAXIMUM];   /* active areas, highest priority first */
static uint32_t       active_count;
static uint32_t       rotation;
static int32_t        next_priority_none = PRIORITY_FIRST_NONE;
static cache_entry_t *cache_buckets[CACHE_BUCKETS];
static cache_entry_t *cache_newest, *cache_oldest;
static uint32_t       cache_count;
static slab_cache_t   cache_entry_slab = SLAB_CACHE(cache_entry_t);
static wait_queue_t   input_output_done = WAIT_QUEUE_INITIALIZER;
static sleep_lock_t   swap_lock = SLEEP_LOCK_INITIALIZER;   /* all of the above (docs/kernel/memory.md, "Swap") */

/* A disk backend sleeps, so its I/O runs without the swap lock; zram never sleeps and works under it. */
static void backend_unlock(const swap_area_t *area) {
    if (area->description.backend->sleeps) sleep_lock_release(&swap_lock);
}

static void backend_relock(const swap_area_t *area) {
    if (area->description.backend->sleeps) sleep_lock_acquire(&swap_lock);
}

static void page_copy(uint64_t destination, uint64_t source) {
    uint64_t *to = phys_to_virt(destination);
    const uint64_t *from = phys_to_virt(source);
    for (int word = 0; word < PAGE_WORDS; word++) to[word] = from[word];
}

/* ── Clusters: 256 slots each; a CPU fills its current cluster in order, then takes a partial or free one ── */

static uint64_t cluster_first_slot(uint32_t cluster) { return (uint64_t)cluster * CLUSTER_SLOTS; }

static uint32_t cluster_capacity(const swap_area_t *area, uint32_t cluster) {
    uint64_t start = cluster_first_slot(cluster), end = start + CLUSTER_SLOTS;
    if (start < 1) start = 1;
    if (end > area->description.slot_count) end = area->description.slot_count;
    return end > start ? (uint32_t)(end - start) : 0;
}

static uint32_t *list_head(swap_area_t *area, uint8_t state) {
    return state == CLUSTER_FREE ? &area->free_head : &area->partial_head;
}

static void cluster_list_push(swap_area_t *area, uint32_t index, uint8_t state) {
    swap_cluster_t *cluster = &area->clusters[index];
    cluster->state = state;
    if (state != CLUSTER_FREE && state != CLUSTER_PARTIAL) return;
    uint32_t *head = list_head(area, state);
    cluster->previous = CLUSTER_NONE;
    cluster->next = *head;
    if (*head != CLUSTER_NONE) area->clusters[*head].previous = index;
    *head = index;
}

static void cluster_list_remove(swap_area_t *area, uint32_t index) {
    swap_cluster_t *cluster = &area->clusters[index];
    if (cluster->state != CLUSTER_FREE && cluster->state != CLUSTER_PARTIAL) return;
    if (cluster->previous != CLUSTER_NONE) area->clusters[cluster->previous].next = cluster->next;
    else *list_head(area, cluster->state) = cluster->next;
    if (cluster->next != CLUSTER_NONE) area->clusters[cluster->next].previous = cluster->previous;
}

static void cluster_state_free(swap_cluster_t *cluster) {
    kfree(cluster->counts);
    kfree(cluster->owners);
    kfree(cluster->backend_slots);
    cluster->counts = NULL;
    cluster->owners = NULL;
    cluster->backend_slots = NULL;
}

/* Per-slot state exists while a cluster has used slots, so an idle area costs only its cluster table. */
static int cluster_state_allocate(swap_area_t *area, swap_cluster_t *cluster) {
    if (cluster->counts) return 1;
    uint32_t backend_bytes = area->description.backend->slot_bytes * CLUSTER_SLOTS;
    cluster->counts = kmalloc(CLUSTER_SLOTS * sizeof(uint32_t));
    cluster->owners = kmalloc(CLUSTER_SLOTS * sizeof(uint32_t));
    cluster->backend_slots = backend_bytes ? kmalloc(backend_bytes) : NULL;
    if (!cluster->counts || !cluster->owners || (backend_bytes && !cluster->backend_slots)) {
        cluster_state_free(cluster);
        return 0;
    }
    memset(cluster->counts, 0, CLUSTER_SLOTS * sizeof(uint32_t));
    memset(cluster->owners, 0, CLUSTER_SLOTS * sizeof(uint32_t));
    if (backend_bytes) memset(cluster->backend_slots, 0, backend_bytes);
    return 1;
}

/* The cluster a CPU stops filling goes to the free or partial list, or to no list while it is full. */
static void cluster_retire(swap_area_t *area, uint32_t index) {
    swap_cluster_t *cluster = &area->clusters[index];
    if (!cluster->used) {
        cluster_state_free(cluster);
        cluster_list_push(area, index, CLUSTER_FREE);
    } else {
        cluster_list_push(area, index, cluster->used < cluster_capacity(area, index) ? CLUSTER_PARTIAL : CLUSTER_FULL);
    }
}

static uint32_t cluster_take(swap_area_t *area) {
    uint32_t index = area->partial_head != CLUSTER_NONE ? area->partial_head : area->free_head;
    if (index == CLUSTER_NONE) return CLUSTER_NONE;
    cluster_list_remove(area, index);
    area->clusters[index].state = CLUSTER_CURRENT;
    return index;
}

/* O(1) amortized: the CPU's cluster hands out slots in order, so swap-out writes are sequential on disk. */
static uint64_t area_slot_allocate(swap_area_t *area) {
    cpu_cluster_t *current = &area->cpu_clusters[sched_current_cpu()];
    while (area->used_slots < area->usable_slots) {
        if (current->cluster == CLUSTER_NONE) {
            current->cluster = cluster_take(area);
            current->offset = 0;
            if (current->cluster == CLUSTER_NONE) return 0;
        }
        swap_cluster_t *cluster = &area->clusters[current->cluster];
        if (!cluster_state_allocate(area, cluster)) return 0;
        uint64_t base = cluster_first_slot(current->cluster);
        while (current->offset < CLUSTER_SLOTS) {
            uint64_t slot = base + current->offset++;
            if (slot < 1 || slot >= area->description.slot_count || cluster->counts[slot - base]) continue;
            cluster->counts[slot - base] = 1;
            cluster->used++;
            area->used_slots++;
            return slot;
        }
        cluster_retire(area, current->cluster);
        current->cluster = CLUSTER_NONE;
    }
    return 0;
}

static swap_area_t *entry_area(swap_entry_t entry) {
    uint32_t index = SWAP_ENTRY_AREA(entry);
    return index < SWAP_AREA_MAXIMUM ? areas[index] : NULL;
}

static uint32_t *slot_count(swap_area_t *area, uint64_t slot) {
    if (slot >= area->description.slot_count) return NULL;
    swap_cluster_t *cluster = &area->clusters[slot / CLUSTER_SLOTS];
    return cluster->counts ? &cluster->counts[slot % CLUSTER_SLOTS] : NULL;
}

void *swap_backend_slot(swap_area_t *area, uint64_t slot) {
    swap_cluster_t *cluster = &area->clusters[slot / CLUSTER_SLOTS];
    return cluster->backend_slots + (slot % CLUSTER_SLOTS) * area->description.backend->slot_bytes;
}

void *swap_backend_data(const swap_area_t *area) { return area->description.backend_data; }

static void slot_release(swap_area_t *area, uint64_t slot) {
    uint32_t index = (uint32_t)(slot / CLUSTER_SLOTS);
    swap_cluster_t *cluster = &area->clusters[index];
    if (area->description.backend->release) area->description.backend->release(area, slot);
    uint32_t *owner = &cluster->owners[slot % CLUSTER_SLOTS];
    if (*owner && owner_hooks.release) owner_hooks.release(*owner);
    *owner = 0;
    cluster->counts[slot % CLUSTER_SLOTS] = 0;
    cluster->used--;
    area->used_slots--;
    if (cluster->state == CLUSTER_FULL) {
        cluster_list_push(area, index, CLUSTER_PARTIAL);
    } else if (!cluster->used && cluster->state == CLUSTER_PARTIAL) {
        cluster_list_remove(area, index);
        cluster_state_free(cluster);
        cluster_list_push(area, index, CLUSTER_FREE);
    }
}

/* ── Swap cache: pages under swap-out and readahead pages, hashed by entry ── */

static uint32_t cache_bucket(swap_entry_t entry) { return (uint32_t)((entry * HASH_MULTIPLIER) >> HASH_SHIFT) % CACHE_BUCKETS; }

static cache_entry_t **cache_slot(swap_entry_t entry) {
    cache_entry_t **link = &cache_buckets[cache_bucket(entry)];
    while (*link && (*link)->entry != entry) link = &(*link)->hash_next;
    return link;
}

/* Unlinks the entry and returns its page with the cache's reference. */
static uint64_t cache_take(cache_entry_t **link) {
    cache_entry_t *cached = *link;
    uint64_t physical = cached->physical;
    *link = cached->hash_next;
    if (cached->older) cached->older->newer = cached->newer; else cache_oldest = cached->newer;
    if (cached->newer) cached->newer->older = cached->older; else cache_newest = cached->older;
    cache_count--;
    kfree(cached);
    return physical;
}

static void cache_drop(cache_entry_t **link) { pmm_free((void *)cache_take(link)); }

static void cache_trim(void) {
    for (cache_entry_t *cached = cache_oldest; cache_count > CACHE_LIMIT && cached; ) {
        cache_entry_t *newer = cached->newer;
        if (cached->state == CACHE_CLEAN) cache_drop(cache_slot(cached->entry));
        cached = newer;
    }
}

/* Takes a reference on physical for the cache; 0 when the entry cannot be allocated. */
static int cache_insert(swap_entry_t entry, uint64_t physical, cache_state_t state) {
    cache_entry_t *cached = slab_allocate(&cache_entry_slab);
    if (!cached) return 0;
    pmm_page_reference(physical);
    cache_entry_t **bucket = &cache_buckets[cache_bucket(entry)];
    *cached = (cache_entry_t){ .entry = entry, .physical = physical, .hash_next = *bucket, .older = cache_newest,
                               .state = (uint8_t)state };
    *bucket = cached;
    if (cache_newest) cache_newest->newer = cached; else cache_oldest = cached;
    cache_newest = cached;
    cache_count++;
    cache_trim();
    return 1;
}

uint64_t swap_cached_pages(void) { return cache_count; }

/* ── Areas ── */

static void priority_list_insert(swap_area_t *area) {
    uint32_t position = active_count++;
    while (position && by_priority[position - 1]->description.priority < area->description.priority) {
        by_priority[position] = by_priority[position - 1];
        position--;
    }
    by_priority[position] = area;
    area->active = 1;
}

static int name_equal(const char *first, const char *second) {
    while (*first && *first == *second) { first++; second++; }
    return *first == *second;
}

static swap_area_t *area_named(const char *name) {
    for (uint32_t index = 0; index < SWAP_AREA_MAXIMUM; index++)
        if (areas[index] && name_equal(areas[index]->name, name)) return areas[index];
    return NULL;
}

static void area_free(swap_area_t *area) {
    for (uint32_t index = 0; area->clusters && index < area->cluster_count; index++) cluster_state_free(&area->clusters[index]);
    kfree(area->clusters);
    kfree(area);
}

static int area_reserve_bad_slots(swap_area_t *area) {
    for (uint32_t index = 0; index < area->description.bad_count; index++) {
        uint64_t slot = area->description.bad_slots[index];
        if (!slot || slot >= area->description.slot_count) continue;
        swap_cluster_t *cluster = &area->clusters[slot / CLUSTER_SLOTS];
        if (!cluster_state_allocate(area, cluster)) return 0;
        if (cluster->counts[slot % CLUSTER_SLOTS]) continue;
        cluster->counts[slot % CLUSTER_SLOTS] = SLOT_BAD;
        cluster->used++;
        area->usable_slots--;
    }
    return 1;
}

static void area_clusters_link(swap_area_t *area) {
    for (uint32_t index = area->cluster_count; index-- > 0; ) {
        swap_cluster_t *cluster = &area->clusters[index];
        if (cluster->used >= cluster_capacity(area, index)) cluster_list_push(area, index, CLUSTER_FULL);
        else cluster_list_push(area, index, cluster->used ? CLUSTER_PARTIAL : CLUSTER_FREE);
    }
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) area->cpu_clusters[cpu].cluster = CLUSTER_NONE;
}

static int area_add(const swap_area_description_t *description) {
    if (area_named(description->name)) return -EBUSY;
    uint32_t index = 0;
    while (index < SWAP_AREA_MAXIMUM && areas[index]) index++;
    if (index == SWAP_AREA_MAXIMUM) return -EPERM;
    swap_area_t *area = kmalloc(sizeof(*area));
    if (!area) return -ENOMEM;
    memset(area, 0, sizeof(*area));
    area->description = *description;
    for (uint32_t character = 0; character + 1 < SWAP_NAME_LENGTH && description->name[character]; character++)
        area->name[character] = description->name[character];
    area->description.name = area->name;
    area->index = index;
    area->usable_slots = description->slot_count - 1;
    area->cluster_count = (uint32_t)((description->slot_count + CLUSTER_SLOTS - 1) / CLUSTER_SLOTS);
    area->clusters = kmalloc(area->cluster_count * sizeof(swap_cluster_t));
    if (area->clusters) memset(area->clusters, 0, area->cluster_count * sizeof(swap_cluster_t));
    area->free_head = area->partial_head = CLUSTER_NONE;
    if (!area->clusters || !area_reserve_bad_slots(area)) {
        area_free(area);
        return -ENOMEM;
    }
    area_clusters_link(area);
    if (area->description.priority == SWAP_PRIORITY_NONE) area->description.priority = next_priority_none--;
    areas[index] = area;
    priority_list_insert(area);
    return (int)index;
}

int swap_area_add(const swap_area_description_t *description) {
    if (description->slot_count < 2) return -EINVAL;
    sleep_lock_acquire(&swap_lock);
    int result = area_add(description);
    sleep_lock_release(&swap_lock);
    return result;
}

swap_area_t *swap_area_deactivate(const char *name) {
    sleep_lock_acquire(&swap_lock);
    swap_area_t *area = area_named(name);
    if (area && area->active) {
        uint32_t position = 0;
        while (by_priority[position] != area) position++;
        for (active_count--; position < active_count; position++) by_priority[position] = by_priority[position + 1];
        area->active = 0;
    } else {
        area = NULL;
    }
    sleep_lock_release(&swap_lock);
    return area;
}

void swap_area_reactivate(swap_area_t *area) {
    sleep_lock_acquire(&swap_lock);
    priority_list_insert(area);
    sleep_lock_release(&swap_lock);
}

uint32_t swap_area_index(const swap_area_t *area) { return area->index; }

uint64_t swap_area_used_slots(const swap_area_t *area) { return __atomic_load_n(&area->used_slots, __ATOMIC_RELAXED); }

static int area_idle(void *context) {
    const swap_area_t *area = context;
    return !area->writes_in_flight && !area->reads_in_flight && !swap_area_used_slots(area);
}

static void area_clean_pages_drop(const swap_area_t *area) {
    for (uint32_t bucket = 0; bucket < CACHE_BUCKETS; bucket++)
        for (cache_entry_t **link = &cache_buckets[bucket]; *link; ) {
            if (SWAP_ENTRY_AREA((*link)->entry) == area->index && (*link)->state == CACHE_CLEAN) cache_drop(link);
            else link = &(*link)->hash_next;
        }
}

/* Clean readahead pages of the area go first; pages still referenced keep the area. */
int swap_area_remove(swap_area_t *area) {
    sleep_lock_acquire(&swap_lock);
    area_clean_pages_drop(area);
    sleep_lock_release(&swap_lock);
    if (!wait_queue_wait_timeout(&input_output_done, area_idle, area, tick_count + REMOVE_WAIT_TICKS)) return -EBUSY;
    sleep_lock_acquire(&swap_lock);
    areas[area->index] = NULL;
    sleep_lock_release(&swap_lock);
    if (area->description.backend->destroy) area->description.backend->destroy(area);
    area_free(area);
    return 0;
}

/* ── Slots ── */

static swap_entry_t entry_allocate(void) {
    for (uint32_t group = 0; group < active_count; ) {
        uint32_t group_end = group + 1;
        while (group_end < active_count && by_priority[group_end]->description.priority == by_priority[group]->description.priority)
            group_end++;
        uint32_t size = group_end - group, start = rotation++ % size;
        for (uint32_t step = 0; step < size; step++) {
            swap_area_t *area = by_priority[group + (start + step) % size];
            uint64_t slot = area_slot_allocate(area);
            if (slot) return SWAP_ENTRY(area->index, slot);
        }
        group = group_end;
    }
    return 0;
}

swap_entry_t swap_allocate(void) {
    sleep_lock_acquire(&swap_lock);
    swap_entry_t entry = entry_allocate();
    sleep_lock_release(&swap_lock);
    return entry;
}

int swap_space_available(void) {
    sleep_lock_acquire(&swap_lock);
    int available = 0;
    for (uint32_t index = 0; index < active_count && !available; index++)
        available = by_priority[index]->used_slots < by_priority[index]->usable_slots;
    sleep_lock_release(&swap_lock);
    return available;
}

void swap_set_owner_hooks(const swap_owner_hooks_t *hooks) { owner_hooks = *hooks; }

int swap_owner_reserve(uint32_t owner) { return !owner || !owner_hooks.reserve || owner_hooks.reserve(owner); }

void swap_owner_release(uint32_t owner) {
    if (owner && owner_hooks.release) owner_hooks.release(owner);
}

void swap_slot_owner_set(swap_entry_t entry, uint32_t owner) {
    sleep_lock_acquire(&swap_lock);
    swap_area_t *area = entry_area(entry);
    uint64_t slot = SWAP_ENTRY_SLOT(entry);
    if (area && slot < area->description.slot_count && area->clusters[slot / CLUSTER_SLOTS].owners)
        area->clusters[slot / CLUSTER_SLOTS].owners[slot % CLUSTER_SLOTS] = owner;
    sleep_lock_release(&swap_lock);
}

static void entry_duplicate(swap_entry_t entry) {
    swap_area_t *area = entry_area(entry);
    uint32_t *count = area ? slot_count(area, SWAP_ENTRY_SLOT(entry)) : NULL;
    if (count && *count && *count < COUNT_MAXIMUM) (*count)++;
}

void swap_duplicate(swap_entry_t entry) {
    sleep_lock_acquire(&swap_lock);
    entry_duplicate(entry);
    sleep_lock_release(&swap_lock);
}

/* The slot of a page under a disk write is released by the writer, so it cannot be reused before the write ends. */
static void entry_free(swap_entry_t entry) {
    swap_area_t *area = entry_area(entry);
    uint64_t slot = SWAP_ENTRY_SLOT(entry);
    uint32_t *count = area ? slot_count(area, slot) : NULL;
    if (!count || !*count || *count == SLOT_BAD || --*count) return;
    cache_entry_t **link = cache_slot(entry);
    if (*link && (*link)->state == CACHE_WRITING) {
        (*link)->free_after_write = 1;
        return;
    }
    if (*link) cache_drop(link);
    slot_release(area, slot);
}

void swap_free(swap_entry_t entry) {
    sleep_lock_acquire(&swap_lock);
    entry_free(entry);
    sleep_lock_release(&swap_lock);
}

/* ── Swap-out and swap-in ── */

int swap_cache_add(swap_entry_t entry, uint64_t physical) {
    sleep_lock_acquire(&swap_lock);
    int added = cache_insert(entry, physical, CACHE_DIRTY);
    sleep_lock_release(&swap_lock);
    return added;
}

/* A page under write stays in the cache: swap_free only marks it, and neither trimming nor a claim takes it. */
static void cache_write(swap_area_t *area, swap_entry_t entry, cache_entry_t *cached) {
    cached->state = CACHE_WRITING;
    area->writes_in_flight++;
    backend_unlock(area);
    int result = area->description.backend->write(area, SWAP_ENTRY_SLOT(entry), phys_to_virt(cached->physical));
    backend_relock(area);
    area->writes_in_flight--;
    area->writes_completed++;
    cached->state = result == 0 ? CACHE_CLEAN : CACHE_DIRTY;
    int release = cached->free_after_write;
    if (result == 0 || release) cache_drop(cache_slot(entry));
    if (release) slot_release(area, SWAP_ENTRY_SLOT(entry));
    wait_queue_wake_all(&input_output_done);
}

void swap_write_out(swap_entry_t entry) {
    sleep_lock_acquire(&swap_lock);
    swap_area_t *area = entry_area(entry);
    cache_entry_t *cached = *cache_slot(entry);
    if (area && cached && cached->state == CACHE_DIRTY) cache_write(area, entry, cached);   /* else a fault took it back */
    sleep_lock_release(&swap_lock);
}

/* Used by more than minimum_count references and not cached; a pin may not reach SLOT_BAD. */
static int slot_readable(swap_area_t *area, uint64_t slot, uint32_t minimum_count) {
    uint32_t *count = slot_count(area, slot);
    return count && *count > minimum_count && *count < COUNT_MAXIMUM && !*cache_slot(SWAP_ENTRY(area->index, slot));
}

/* The used, uncached slots after slot in the same cluster come along in one request while memory is not low. */
static uint32_t read_ahead_plan(swap_area_t *area, uint64_t slot, void **pages) {
    uint32_t count = 1;
    while (count < SWAP_READAHEAD_PAGES && (slot + count) % CLUSTER_SLOTS && slot_readable(area, slot + count, 0) && !reclaim_memory_low()) {
        uint64_t physical = (uint64_t)(uintptr_t)pmm_allocate_page(MEMORY_TAG);
        if (!physical) break;
        pages[count++] = phys_to_virt(physical);
    }
    return count;
}

/* Each slot read keeps a reference meanwhile, so its cluster and backend state stay while the I/O sleeps. */
static void slots_pin(swap_area_t *area, uint64_t slot, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) entry_duplicate(SWAP_ENTRY(area->index, slot + index));
}

static void slots_unpin(swap_area_t *area, uint64_t slot, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) entry_free(SWAP_ENTRY(area->index, slot + index));
}

static int backend_read(swap_area_t *area, uint64_t slot, void *const *pages, uint32_t count) {
    area->reads_in_flight++;
    backend_unlock(area);
    pressure_stall_begin();
    int result = area->description.backend->read(area, slot, pages, count);
    pressure_stall_end();
    backend_relock(area);
    area->reads_in_flight--;
    wait_queue_wake_all(&input_output_done);
    return result;
}

/* Fills physical (the caller's new page) from the backend; the readahead pages that someone still uses go to the cache. */
static uint64_t swap_read(swap_area_t *area, uint64_t slot, uint64_t physical) {
    void *pages[SWAP_READAHEAD_PAGES];
    pages[0] = phys_to_virt(physical);
    uint32_t count = area->description.backend->sleeps ? read_ahead_plan(area, slot, pages) : 1;
    uint64_t writes_before = area->writes_completed;
    slots_pin(area, slot, count);
    int result = backend_read(area, slot, pages, count);
    for (uint32_t index = 1; index < count; index++) {
        uint64_t neighbour = virt_to_phys(pages[index]);
        if (result == 0 && area->writes_completed == writes_before && slot_readable(area, slot + index, 1)) cache_insert(SWAP_ENTRY(area->index, slot + index), neighbour, CACHE_CLEAN);
        pmm_free((void *)neighbour);
    }
    slots_unpin(area, slot, count);
    if (result == 0) return physical;
    pmm_free((void *)physical);
    serial_puts("[SWAP] read error\n");
    return 0;
}

static int entry_in_use(swap_area_t *area, swap_entry_t entry) {
    uint32_t *count = slot_count(area, SWAP_ENTRY_SLOT(entry));
    return count && *count && *count != SLOT_BAD;
}

/* The cached page itself when it is free to take: the only reference, and no write in flight. */
static uint64_t cache_claim(swap_area_t *area, swap_entry_t entry) {
    cache_entry_t **link = cache_slot(entry);
    uint32_t *count = slot_count(area, SWAP_ENTRY_SLOT(entry));
    if (!*link || !count || *count != 1 || (*link)->state == CACHE_WRITING) return 0;
    return cache_take(link);
}

/* The cached page when the caller may take it; else 0, and *needed says whether the slot still needs reading. */
static uint64_t cached_claim(swap_entry_t entry, int *needed) {
    swap_area_t *area = entry_area(entry);
    uint64_t physical = area && entry_in_use(area, entry) ? cache_claim(area, entry) : 0;
    *needed = !physical && area && entry_in_use(area, entry);
    return physical;
}

/* page is the caller's new page: filled from the cache or the backend, or freed when it is not needed any more. */
static uint64_t page_fill(swap_entry_t entry, uint64_t page) {
    int needed;
    uint64_t claimed = cached_claim(entry, &needed);
    if (!needed) {
        pmm_free((void *)page);
        return claimed;
    }
    cache_entry_t *cached = *cache_slot(entry);
    if (!cached) return swap_read(entry_area(entry), SWAP_ENTRY_SLOT(entry), page);
    page_copy(page, cached->physical);   /* a write is in flight or other PTEs share the slot */
    return page;
}

uint64_t swap_in(swap_entry_t entry) {
    int needed;
    sleep_lock_acquire(&swap_lock);
    uint64_t physical = cached_claim(entry, &needed);
    sleep_lock_release(&swap_lock);
    if (!needed) return physical;
    uint64_t page = (uint64_t)(uintptr_t)page_allocate_reclaiming(MEMORY_TAG);   /* may reclaim, so look again after it */
    if (!page) return 0;
    sleep_lock_acquire(&swap_lock);
    physical = page_fill(entry, page);
    sleep_lock_release(&swap_lock);
    return physical;
}

/* ── Totals and /proc/swaps ── */

uint64_t swap_total_pages(void) {
    uint64_t total = 0;
    sleep_lock_acquire(&swap_lock);
    for (uint32_t index = 0; index < active_count; index++) total += by_priority[index]->usable_slots;
    sleep_lock_release(&swap_lock);
    return total;
}

uint64_t swap_free_pages(void) {
    uint64_t free = 0;
    sleep_lock_acquire(&swap_lock);
    for (uint32_t index = 0; index < active_count; index++) free += by_priority[index]->usable_slots - by_priority[index]->used_slots;
    sleep_lock_release(&swap_lock);
    return free;
}

static void swaps_column(text_t *text, int64_t value) {
    text_append_character(text, '\t');
    text_append_signed_decimal(text, value);
    text_append_character(text, '\t');
}

static void areas_format(text_t *text) {
    text_append_left_aligned(text, "Filename", SWAPS_NAME_WIDTH);
    text_append(text, "Type\t\tSize\t\tUsed\t\tPriority\n");
    for (uint32_t index = 0; index < active_count; index++) {
        const swap_area_t *area = by_priority[index];
        text_append_left_aligned(text, area->name, SWAPS_NAME_WIDTH);
        text_append_left_aligned(text, area->description.backend->type, SWAPS_COLUMN_WIDTH / 2);
        swaps_column(text, (int64_t)(area->usable_slots * KILOBYTES_PER_PAGE));
        swaps_column(text, (int64_t)(swap_area_used_slots(area) * KILOBYTES_PER_PAGE));
        text_append_signed_decimal(text, area->description.priority);
        text_append_character(text, '\n');
    }
}

uint64_t swap_format_areas(text_t *text) {
    sleep_lock_acquire(&swap_lock);
    areas_format(text);
    sleep_lock_release(&swap_lock);
    return text->length;
}
