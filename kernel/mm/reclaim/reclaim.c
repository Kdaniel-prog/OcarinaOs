/* kernel/mm/reclaim/reclaim.c — watermarks, a reclaim thread that sleeps on a wait queue, direct reclaim (see docs/kernel/memory.md). */
#include "reclaim.h"
#include "mm/physical/pmm.h"
#include "vfs/cache/page_cache.h"
#include "sched/sched.h"
#include "hal/platform/serial.h"
#include "core/kernel_services.h"
#include "pressure.h"
#include "mm/reclaim/swap/swap.h"
#include "mm/physical/page_owner.h"

#define KILOBYTES_PER_PAGE             4
#define MINIMUM_FREE_KILOBYTES_LOWEST  128        /* Linux min_free_kbytes bounds */
#define MINIMUM_FREE_KILOBYTES_HIGHEST 262144
#define WATERMARK_SCALE_FACTOR         10         /* Linux watermark_scale_factor: 0.1 % of RAM between watermarks */
#define WATERMARK_SCALE_DIVISOR        10000
#define RECLAIM_BATCH                  32         /* Linux SWAP_CLUSTER_MAX */
#define CACHE_TRIM_BATCHES             4          /* this many batches of inactive file pages: reclaim only those */
#define SCAN_BUDGET_FACTOR             16         /* present PTEs looked at per page wanted */
#define GROUP_SCAN_FACTOR              16         /* a cgroup's pages are a small part of every address space: look further */
#define GROUP_EMPTY_PASSES             8          /* reclaim_group gives up after this many passes that free nothing */
#define SWAPPINESS_TOTAL               200
#define RECLAIM_FAILURES_MAXIMUM       16         /* Linux MAX_RECLAIM_RETRIES for kswapd */
#define DIRECT_RECLAIM_ATTEMPTS        4
#define OUT_OF_MEMORY_ATTEMPTS         4          /* victims killed for one allocation before it fails */

int64_t reclaim_swappiness = 60;

static uint64_t     watermark_minimum, watermark_low, watermark_high;
static wait_queue_t reclaim_wait = WAIT_QUEUE_INITIALIZER;
static int          reclaim_requested;          /* atomic, like the failure count: allocating threads set and clear them */
static int          reclaim_failures;           /* futile passes in a row; the thread gives up until direct reclaim works */
static void       (*address_space_scanner)(reclaim_scan_t *scan);
static int        (*out_of_memory_handler)(void);
static uint64_t   (*cache_shrinker)(uint64_t target);

static uint64_t square_root(uint64_t value) {
    uint64_t root = value, next = (value + 1) / 2;
    while (next < root) {
        root = next;
        next = (root + value / root) / 2;
    }
    return root;
}

/* Linux: min_free_kbytes = sqrt(16 * RAM in kB); low and high are 0.1 % of RAM (at least min / 4) apart above it. */
static void watermarks_compute(void) {
    uint64_t minimum_kilobytes = square_root(pmm_total_pages() * KILOBYTES_PER_PAGE * 16);
    if (minimum_kilobytes < MINIMUM_FREE_KILOBYTES_LOWEST) minimum_kilobytes = MINIMUM_FREE_KILOBYTES_LOWEST;
    if (minimum_kilobytes > MINIMUM_FREE_KILOBYTES_HIGHEST) minimum_kilobytes = MINIMUM_FREE_KILOBYTES_HIGHEST;
    watermark_minimum = minimum_kilobytes / KILOBYTES_PER_PAGE;
    uint64_t step = pmm_total_pages() * WATERMARK_SCALE_FACTOR / WATERMARK_SCALE_DIVISOR;
    if (step < watermark_minimum / 4) step = watermark_minimum / 4;
    watermark_low = watermark_minimum + step;
    watermark_high = watermark_low + step;
}

void reclaim_set_scanner(void (*scanner)(reclaim_scan_t *scan)) { address_space_scanner = scanner; }

void reclaim_set_out_of_memory_handler(int (*handler)(void)) { out_of_memory_handler = handler; }

void reclaim_set_cache_shrinker(uint64_t (*shrinker)(uint64_t target)) { cache_shrinker = shrinker; }

int reclaim_memory_low(void) { return pmm_free_pages() < watermark_low; }

/* Cold pages of user page tables: lazily freed and (with swap) anonymous pages are freed, file pages unmapped. */
static uint64_t address_space_reclaim(uint64_t target, int swap, reclaim_scope_t *scope) {
    if (!address_space_scanner || !target) return 0;
    uint64_t budget = target * SCAN_BUDGET_FACTOR * (scope && scope->group ? GROUP_SCAN_FACTOR : 1);
    reclaim_scan_t scan = { .target = target, .budget = budget, .swap = swap, .scope = scope };
    address_space_scanner(&scan);
    return scan.freed + page_cache_reclaim(scan.unmapped, scope);
}

/* Linux get_scan_count: file and anonymous pages in the ratio (200 - swappiness) : swappiness, but a large inactive
   file list is trimmed alone (cache_trim_mode), so one big file read does not push running programs out. */
static uint64_t reclaim_batch_in(reclaim_scope_t *scope) {
    uint64_t anonymous_target = RECLAIM_BATCH * (uint64_t)reclaim_swappiness / SWAPPINESS_TOTAL;
    if (page_cache_inactive_pages() >= RECLAIM_BATCH * CACHE_TRIM_BATCHES) anonymous_target = 0;
    uint64_t freed = page_cache_reclaim(RECLAIM_BATCH - anonymous_target, scope);
    if (!scope->group && cache_shrinker && freed < RECLAIM_BATCH) freed += cache_shrinker(RECLAIM_BATCH - freed);
    return freed + address_space_reclaim(RECLAIM_BATCH - freed, swap_space_available(), scope);
}

/* Pages of cgroups within memory.low stay first; when that frees nothing, only memory.min protects (Linux: low is best effort). */
static uint64_t reclaim_batch_for(void *group) {
    reclaim_scope_t scope = { .group = group, .protection = RECLAIM_PROTECT_LOW };
    uint64_t freed = reclaim_batch_in(&scope);
    if (freed || !scope.protection_skipped) return freed;
    scope = (reclaim_scope_t){ .group = group, .protection = RECLAIM_PROTECT_MIN };
    return reclaim_batch_in(&scope);
}

static uint64_t reclaim_batch(void) { return reclaim_batch_for(NULL); }

/* Pages used since the last pass only lose their accessed bit, so the first passes of a cgroup of busy pages may free nothing. */
uint64_t reclaim_group(void *group, uint64_t target) {
    uint64_t freed = 0;
    for (uint32_t empty_passes = 0; freed < target && empty_passes < GROUP_EMPTY_PASSES; ) {
        uint64_t batch = reclaim_batch_for(group);
        freed += batch;
        empty_passes = batch ? 0 : empty_passes + 1;
    }
    return freed;
}

static int reclaim_needed(void *context) {
    (void)context;
    return __atomic_load_n(&reclaim_requested, __ATOMIC_ACQUIRE) && pmm_free_pages() < watermark_high;
}

/* Sleeps until an allocation finds free memory below low, then reclaims up to high (Linux kswapd). Like direct reclaim
   it runs without the kernel lock (docs/kernel/memory.md, "Reclaim"). */
static void reclaim_thread(void) {
    for (;;) {
        wait_queue_wait(&reclaim_wait, reclaim_needed, NULL);
        uint64_t freed = 0;
        while (pmm_free_pages() < watermark_high && (freed = reclaim_batch()))
            __atomic_store_n(&reclaim_failures, 0, __ATOMIC_RELAXED);
        if (!freed && pmm_free_pages() < watermark_high) __atomic_add_fetch(&reclaim_failures, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&reclaim_requested, 0, __ATOMIC_RELEASE);
    }
}

static void reclaim_wake(void) {
    if (__atomic_load_n(&reclaim_failures, __ATOMIC_RELAXED) >= RECLAIM_FAILURES_MAXIMUM) return;
    if (__atomic_exchange_n(&reclaim_requested, 1, __ATOMIC_ACQ_REL)) return;
    wait_queue_wake_all(&reclaim_wait);
}

/* The allocating thread reclaims itself; that time counts as a memory stall (PSI). */
static uint64_t direct_reclaim(void) {
    pressure_stall_begin();
    uint64_t freed = reclaim_batch();
    pressure_stall_end();
    if (freed) __atomic_store_n(&reclaim_failures, 0, __ATOMIC_RELAXED);
    return freed;
}

static void *page_allocate_system(memory_tag_t tag) {
    uint64_t free_pages = pmm_free_pages();
    if (free_pages < watermark_low) reclaim_wake();
    if (free_pages < watermark_minimum) direct_reclaim();
    void *page = pmm_allocate_page(tag);
    for (int attempt = 0; !page && attempt < DIRECT_RECLAIM_ATTEMPTS && direct_reclaim(); attempt++)
        page = pmm_allocate_page(tag);
    for (int attempt = 0; !page && attempt < OUT_OF_MEMORY_ATTEMPTS && out_of_memory_handler && out_of_memory_handler(); attempt++)
        page = pmm_allocate_page(tag);
    return page;
}

/* The page is charged to the calling process's memory cgroup first, which may reclaim, throttle or kill inside that cgroup. */
void *page_allocate_reclaiming(memory_tag_t tag) {
    uint32_t owner = page_owner_charge(tag);
    if (owner == PAGE_OWNER_REFUSED) return NULL;
    void *page = page_allocate_system(tag);
    if (!page && owner != PAGE_OWNER_NONE) page_owner_uncharge(owner, tag);
    else if (owner != PAGE_OWNER_NONE) pmm_page_owner_set((uint64_t)(uintptr_t)page, owner);
    return page;
}

void *page_allocate_without_waiting(memory_tag_t tag) {
    if (pmm_free_pages() < watermark_low) return NULL;
    uint32_t owner = page_owner_charge_without_waiting(tag);
    if (owner == PAGE_OWNER_REFUSED) return NULL;
    void *page = pmm_allocate_page(tag);
    if (!page && owner != PAGE_OWNER_NONE) page_owner_uncharge(owner, tag);
    else if (owner != PAGE_OWNER_NONE) pmm_page_owner_set((uint64_t)(uintptr_t)page, owner);
    return page;
}

void reclaim_initialize(void) {
    watermarks_compute();
    serial_puts("[MEM] watermarks: min ");
    serial_put_decimal(watermark_minimum * KILOBYTES_PER_PAGE);
    serial_puts(" kB, low ");
    serial_put_decimal(watermark_low * KILOBYTES_PER_PAGE);
    serial_puts(" kB, high ");
    serial_put_decimal(watermark_high * KILOBYTES_PER_PAGE);
    serial_puts(" kB\n");
    kernel_thread_start_lock_free(reclaim_thread);
}
