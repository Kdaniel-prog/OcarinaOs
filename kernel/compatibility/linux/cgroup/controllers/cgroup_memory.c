/* kernel/compatibility/linux/cgroup/controllers/cgroup_memory.c — the cgroup v2 memory controller: charges pages and swap slots, limits, protection and throttling; see docs/kernel/memory.md ("Memory cgroups"). */
#include "compatibility/linux/cgroup/cgroup_internal.h"
#include "compatibility/linux/memory/reclaim/out_of_memory.h"
#include "core/kernel_services.h"
#include "mm/physical/page_owner.h"
#include "mm/reclaim/pressure.h"
#include "mm/reclaim/reclaim.h"
#include "mm/reclaim/swap/swap.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/time/system_timer.h"

#define PAGE_BYTES               4096
#define CHARGE_ATTEMPTS          5            /* reclaim and OOM rounds for one charge before the allocation fails */
#define RECLAIM_PAGES            32           /* Linux SWAP_CLUSTER_MAX */
#define CHARGE_BATCH             64           /* charges above memory.high that are reclaimed and throttled together (Linux MEMCG_CHARGE_BATCH) */
#define RECLAIM_STALLS           16           /* memory.max write: rounds without progress before giving up */
#define OVERAGE_ONE              1000         /* overage is counted per mille of memory.high */
#define THROTTLE_TICKS_MAXIMUM   (2 * SYSTEM_TIMER_TICKS_PER_SECOND)   /* Linux MEMCG_MAX_HIGH_DELAY_JIFFIES: two seconds */
#define PROTECTION_CLAMP         (1ULL << 32) /* pages; keeps the proportional share below 2^64 */

static const char *const event_names[MEMORY_EVENT_COUNT] = { "low", "high", "max", "oom", "oom_kill" };

static id_table_t   owners = ID_TABLE_INITIALIZER(1);   /* owner id -> cgroup, for the frames and swap slots charged to it */
static spinlock_t   owners_lock = SPINLOCK_INITIALIZER;
static cgroup_t    *dying_list;                         /* removed cgroups that still have charges; touched under the kernel lock */
static uint32_t     protected_cgroups;                  /* cgroups with memory.min or memory.low set */
static wait_queue_t throttle_wait = WAIT_QUEUE_INITIALIZER;

static uint64_t minimum_of(uint64_t first, uint64_t second) { return first < second ? first : second; }

static uint64_t load(const uint64_t *counter) { return __atomic_load_n(counter, __ATOMIC_RELAXED); }

static void add(uint64_t *counter, uint64_t amount) { __atomic_fetch_add(counter, amount, __ATOMIC_SEQ_CST); }

static void subtract(uint64_t *counter, uint64_t amount) { __atomic_fetch_sub(counter, amount, __ATOMIC_SEQ_CST); }

static int within(const cgroup_t *cgroup, const cgroup_t *subtree) {
    for (; cgroup; cgroup = cgroup->parent)
        if (cgroup == subtree) return 1;
    return 0;
}

/* ── Events ──────────────────────────────────────────────────────────── */

/* Every event is counted in the cgroup and all its ancestors (memory.events is hierarchical). */
static void events_count(cgroup_t *cgroup, cgroup_memory_event_t event) {
    for (; cgroup && cgroup->parent; cgroup = cgroup->parent) add(&cgroup->memory.events[event], 1);
}

/* Counts the event and wakes the pollers and inotify watchers of memory.events. */
static void event_raise(cgroup_t *cgroup, cgroup_memory_event_t event) {
    events_count(cgroup, event);
    for (; cgroup && cgroup->parent; cgroup = cgroup->parent) cgroup_notify(cgroup, CGROUP_NOTIFY_MEMORY_EVENTS);
}

void cgroup_memory_oom_kill_event(const linux_process_t *process) { event_raise(process->cgroup, MEMORY_EVENT_OOM_KILL); }

cgroup_t *cgroup_memory_oom_group(const linux_process_t *victim, const cgroup_t *domain) {
    cgroup_t *group = NULL;
    for (cgroup_t *level = victim->cgroup; level && level->parent; level = level->parent) {
        if (level->memory.oom_group) group = level;
        if (level == domain) break;
    }
    return group;
}

/* ── Protection (memory.min and memory.low) ──────────────────────────── */

static void protected_apply(uint64_t *recorded, uint64_t *parent_sum, uint64_t value) {
    uint64_t old = __atomic_exchange_n(recorded, value, __ATOMIC_SEQ_CST);
    if (value != old) add(parent_sum, value - old);
}

/* Keeps the parent's sums of the children's protected usage current (Linux propagate_protected_usage). */
static void protection_refresh(cgroup_t *level) {
    if (!__atomic_load_n(&protected_cgroups, __ATOMIC_RELAXED)) return;
    cgroup_memory_t *memory = &level->memory;
    uint64_t usage = load(&memory->usage);
    protected_apply(&memory->protected_low, &level->parent->memory.children_low, minimum_of(usage, memory->low));
    protected_apply(&memory->protected_minimum, &level->parent->memory.children_minimum, minimum_of(usage, memory->minimum));
}

static void protection_set(cgroup_t *cgroup, uint64_t low, uint64_t minimum) {
    int was_set = cgroup->memory.low || cgroup->memory.minimum;
    int is_set = low || minimum;
    if (is_set && !was_set) __atomic_fetch_add(&protected_cgroups, 1, __ATOMIC_SEQ_CST);
    cgroup->memory.low = low;
    cgroup->memory.minimum = minimum;
    protection_refresh(cgroup);
    if (!is_set && was_set) __atomic_fetch_sub(&protected_cgroups, 1, __ATOMIC_SEQ_CST);
}

/* Linux effective_protection: a cgroup keeps min(usage, setting) of its pages, scaled down when its siblings together claim more than the parent keeps. */
static uint64_t protection_effective(const cgroup_t *cgroup, const cgroup_t *root, int minimum) {
    if (cgroup == root) return 0;
    const cgroup_memory_t *memory = &cgroup->memory;
    uint64_t setting = minimum ? memory->minimum : memory->low;
    const cgroup_t *parent = cgroup->parent;
    if (parent == root) return setting;
    uint64_t parent_effective = minimum_of(protection_effective(parent, root, minimum), PROTECTION_CLAMP);
    uint64_t protected = minimum_of(load(&memory->usage), setting);
    uint64_t siblings = load(minimum ? &parent->memory.children_minimum : &parent->memory.children_low);
    return siblings > parent_effective ? protected * parent_effective / siblings : protected;
}

/* What reclaim may do with the pages of one cgroup: all of them, none, or (cacheable == 0) only the share above its protection. */
typedef struct reclaim_decision {
    int allowed;
    int cacheable;   /* the answer holds for every page of the cgroup during this pass */
    int breached;    /* the pages are below memory.low: counted in memory.events */
} reclaim_decision_t;

/* Pages above the protection go one by one in proportion: every page adds (usage - protection), one goes per usage added. */
static int share_take(cgroup_t *cgroup, uint64_t usage, uint64_t protection) {
    uint64_t credit = __atomic_add_fetch(&cgroup->memory.reclaim_credit, usage - protection, __ATOMIC_RELAXED);
    if (credit < usage) return 0;
    subtract(&cgroup->memory.reclaim_credit, usage);
    return 1;
}

static reclaim_decision_t reclaim_decide(cgroup_t *cgroup, reclaim_scope_t *scope) {
    const cgroup_t *root = scope->group ? scope->group : cgroup_root();
    reclaim_decision_t decision = { .allowed = within(cgroup, root), .cacheable = 1 };
    if (!decision.allowed || !__atomic_load_n(&protected_cgroups, __ATOMIC_RELAXED)) return decision;
    uint64_t usage = load(&cgroup->memory.usage);
    uint64_t minimum = protection_effective(cgroup, root, 1), low = protection_effective(cgroup, root, 0);
    uint64_t protection = scope->protection == RECLAIM_PROTECT_LOW && low > minimum ? low : minimum;
    decision.breached = scope->protection == RECLAIM_PROTECT_MIN && usage <= low && usage > minimum;
    decision.allowed = usage > protection;
    if (usage > protection && protection) { decision.allowed = share_take(cgroup, usage, protection); decision.cacheable = 0; }
    if (!decision.allowed) scope->protection_skipped = 1;
    return decision;
}

static int memory_reclaimable(uint32_t owner, reclaim_scope_t *scope) {
    if (owner == PAGE_OWNER_NONE) return scope->group == NULL;
    if (owner == scope->cached_owner) return scope->cached_result;
    uint64_t flags = spinlock_acquire_save(&owners_lock);
    cgroup_t *cgroup = id_table_find(&owners, owner);
    reclaim_decision_t decision = cgroup ? reclaim_decide(cgroup, scope) : (reclaim_decision_t){ .allowed = 1, .cacheable = 1 };
    spinlock_release_restore(&owners_lock, flags);
    if (decision.breached) events_count(cgroup, MEMORY_EVENT_LOW);   /* no wake-up here: reclaim may hold the page cache lock */
    if (decision.cacheable) { scope->cached_owner = owner; scope->cached_result = decision.allowed; }
    return decision.allowed;
}

/* ── Charging ────────────────────────────────────────────────────────── */

static uint64_t *usage_of(cgroup_t *level, int swap) { return swap ? &level->memory.swap_usage : &level->memory.usage; }

/* Adds one page or swap slot to cgroup and every ancestor but the root; NULL, or the level whose limit it would pass (nothing is charged then). */
/* An atomic maximum: concurrent charges never lower the peak another CPU has just raised. */
static void peak_raise(uint64_t *peak, uint64_t usage) {
    uint64_t seen = load(peak);
    while (usage > seen && !__atomic_compare_exchange_n(peak, &seen, usage, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static cgroup_t *chain_charge(cgroup_t *cgroup, int swap) {
    cgroup_t *level = cgroup;
    for (; level->parent; level = level->parent) {
        uint64_t limit = swap ? level->memory.swap_maximum : level->memory.maximum;
        uint64_t usage = __atomic_add_fetch(usage_of(level, swap), 1, __ATOMIC_SEQ_CST);
        if (usage > limit) break;
        if (!swap) peak_raise(&level->memory.peak, usage);
    }
    if (!level->parent) return NULL;
    for (cgroup_t *undo = cgroup;; undo = undo->parent) {
        subtract(usage_of(undo, swap), 1);
        if (undo == level) break;
    }
    return level;
}

static void chain_uncharge(cgroup_t *cgroup, int swap) {
    for (cgroup_t *level = cgroup; level->parent; level = level->parent) {
        subtract(usage_of(level, swap), 1);
        if (!swap) protection_refresh(level);
    }
}

static uint64_t *tag_counter(cgroup_t *level, memory_tag_t tag) {
    return tag == MEMORY_TAG_FILESYSTEM ? &level->memory.file : &level->memory.anonymous;
}

static void charge_record(cgroup_t *cgroup, memory_tag_t tag) {
    for (cgroup_t *level = cgroup; level->parent; level = level->parent) {
        add(tag_counter(level, tag), 1);
        protection_refresh(level);
    }
    add(&cgroup->memory.own_charges, 1);
}

/* The last charge of a removed cgroup is gone: the services thread frees it. */
static void own_charge_release(cgroup_t *cgroup) {
    if (__atomic_sub_fetch(&cgroup->memory.own_charges, 1, __ATOMIC_SEQ_CST) == 0 && __atomic_load_n(&cgroup->memory.dying, __ATOMIC_SEQ_CST))
        kernel_services_request(KERNEL_SERVICE_CGROUP);
}

static int throttle_never(void *context) {
    (void)context;
    return 0;
}

/* Linux calculate_high_delay: the delay grows with the square of how far usage is over memory.high. */
static void throttle(uint64_t usage, uint64_t high) {
    uint64_t overage = high ? minimum_of((usage - high) * OVERAGE_ONE / high, OVERAGE_ONE) : OVERAGE_ONE;
    uint64_t ticks = 1 + overage * overage * SYSTEM_TIMER_TICKS_PER_SECOND / (OVERAGE_ONE * OVERAGE_ONE);
    wait_queue_wait_timeout(&throttle_wait, throttle_never, NULL, tick_count + minimum_of(ticks, THROTTLE_TICKS_MAXIMUM));
}

/* Charges above memory.high are reclaimed in batches; what reclaim cannot remove slows the process down (Linux mem_cgroup_handle_over_high). */
static void high_handle(cgroup_t *cgroup) {
    for (cgroup_t *level = cgroup; level->parent; level = level->parent) {
        uint64_t usage = load(&level->memory.usage), high = level->memory.high;
        if (usage <= high || __atomic_add_fetch(&level->memory.high_charges, 1, __ATOMIC_RELAXED) < CHARGE_BATCH) continue;
        __atomic_store_n(&level->memory.high_charges, 0, __ATOMIC_RELAXED);
        event_raise(level, MEMORY_EVENT_HIGH);
        pressure_stall_begin();
        reclaim_group(level, minimum_of(usage - high, CHARGE_BATCH));
        usage = load(&level->memory.usage);
        if (usage > high) throttle(usage, high);
        pressure_stall_end();
    }
}

/* A cgroup is at memory.max: reclaim inside it, and kill inside it when that frees nothing; 0 when neither helped. */
static int limit_relieve(cgroup_t *limited, uint32_t attempt) {
    if (attempt == 0) event_raise(limited, MEMORY_EVENT_MAXIMUM);
    pressure_stall_begin();
    uint64_t freed = reclaim_group(limited, RECLAIM_PAGES);
    pressure_stall_end();
    if (freed) return 1;
    event_raise(limited, MEMORY_EVENT_OOM);
    return linux_out_of_memory_group(limited);
}

static cgroup_t *charge_target(void) {
    linux_process_t *process = linux_current_process();
    return process && process->cgroup && process->cgroup->parent ? process->cgroup : NULL;
}

static uint32_t memory_charge(memory_tag_t tag) {
    cgroup_t *cgroup = charge_target();
    if (!cgroup) return PAGE_OWNER_NONE;
    cgroup_t *limited;
    for (uint32_t attempt = 0; (limited = chain_charge(cgroup, 0)); attempt++)
        if (attempt >= CHARGE_ATTEMPTS || !limit_relieve(limited, attempt)) return PAGE_OWNER_REFUSED;
    charge_record(cgroup, tag);
    high_handle(cgroup);
    return cgroup->memory.owner;
}

static int over_high(const cgroup_t *cgroup) {
    for (const cgroup_t *level = cgroup; level->parent; level = level->parent)
        if (load(&level->memory.usage) >= level->memory.high) return 1;
    return 0;
}

/* Page faults without the kernel lock: the address-space lock keeps process->cgroup in place (process_migrate). */
static uint32_t memory_charge_without_waiting(memory_tag_t tag) {
    cgroup_t *cgroup = charge_target();
    if (!cgroup) return PAGE_OWNER_NONE;
    if (over_high(cgroup) || chain_charge(cgroup, 0)) return PAGE_OWNER_REFUSED;
    charge_record(cgroup, tag);
    return cgroup->memory.owner;
}

static void memory_uncharge(uint32_t owner, memory_tag_t tag) {
    uint64_t flags = spinlock_acquire_save(&owners_lock);
    cgroup_t *cgroup = id_table_find(&owners, owner);
    if (cgroup) {
        for (cgroup_t *level = cgroup; level->parent; level = level->parent) subtract(tag_counter(level, tag), 1);
        chain_uncharge(cgroup, 0);
        own_charge_release(cgroup);
    }
    spinlock_release_restore(&owners_lock, flags);
}

/* ── Swap ────────────────────────────────────────────────────────────── */

static int swap_reserve(uint32_t owner) {
    uint64_t flags = spinlock_acquire_save(&owners_lock);
    cgroup_t *cgroup = id_table_find(&owners, owner);
    cgroup_t *limited = cgroup ? chain_charge(cgroup, 1) : NULL;
    if (cgroup && !limited) add(&cgroup->memory.own_charges, 1);
    if (limited) {
        add(&limited->memory.swap_events_maximum, 1);
        add(&cgroup->memory.swap_events_failed, 1);
    }
    spinlock_release_restore(&owners_lock, flags);
    return !limited;
}

static void swap_release(uint32_t owner) {
    uint64_t flags = spinlock_acquire_save(&owners_lock);
    cgroup_t *cgroup = id_table_find(&owners, owner);
    if (cgroup) {
        chain_uncharge(cgroup, 1);
        own_charge_release(cgroup);
    }
    spinlock_release_restore(&owners_lock, flags);
}

/* ── Lifetime ────────────────────────────────────────────────────────── */

int cgroup_memory_attach(cgroup_t *cgroup) {
    uint64_t flags = spinlock_acquire_save(&owners_lock);
    int allocated = id_table_allocate(&owners, cgroup, &cgroup->memory.owner);
    spinlock_release_restore(&owners_lock, flags);
    return allocated ? 0 : -ENOMEM;
}

void cgroup_memory_release(cgroup_t *cgroup) {
    if (!cgroup->memory.owner) return;
    protection_set(cgroup, 0, 0);
    uint64_t flags = spinlock_acquire_save(&owners_lock);
    id_table_remove(&owners, cgroup->memory.owner);
    spinlock_release_restore(&owners_lock, flags);
    cgroup->memory.owner = 0;
}

void cgroup_memory_removed(cgroup_t *cgroup) {
    __atomic_store_n(&cgroup->memory.dying, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&cgroup->memory.own_charges, __ATOMIC_SEQ_CST)) return;
    cgroup_get(cgroup);
    cgroup->memory.dying_next = dying_list;
    dying_list = cgroup;
}

/* The services thread; cgroup_memory_removed adds to the list under the same cgroup lock. */
void cgroup_memory_dying_release(void) {
    cgroup_lock_acquire();
    for (cgroup_t **link = &dying_list; *link; ) {
        cgroup_t *cgroup = *link;
        if (__atomic_load_n(&cgroup->memory.own_charges, __ATOMIC_SEQ_CST)) { link = &cgroup->memory.dying_next; continue; }
        *link = cgroup->memory.dying_next;
        cgroup_put(cgroup);
    }
    cgroup_lock_release();
}

void cgroup_memory_initialize(void) {
    static const page_owner_hooks_t page_hooks = {
        .charge = memory_charge, .charge_without_waiting = memory_charge_without_waiting,
        .uncharge = memory_uncharge, .reclaimable = memory_reclaimable,
    };
    static const swap_owner_hooks_t swap_hooks = { .reserve = swap_reserve, .release = swap_release };
    page_owner_set_hooks(&page_hooks);
    swap_set_owner_hooks(&swap_hooks);
}

/* ── Interface files ─────────────────────────────────────────────────── */

static void bytes_show(cgroup_text_t *text, uint64_t pages) {
    if (pages == CGROUP_LIMIT_MAXIMUM) cgroup_text_append(text, "max");
    else cgroup_text_append_decimal(text, pages * PAGE_BYTES);
    cgroup_text_append(text, "\n");
}

/* Linux page_counter_memparse: "max", or bytes with an optional K, M or G suffix, rounded down to pages. */
static int pages_parse(char *command, uint64_t *pages) {
    if (cgroup_name_compare(command, "max") == 0) { *pages = CGROUP_LIMIT_MAXIMUM; return 0; }
    uint64_t length = 0, shift = 0, bytes;
    while (command[length]) length++;
    if (length > 1) {
        char suffix = command[length - 1];
        shift = suffix == 'k' || suffix == 'K' ? 10 : suffix == 'm' || suffix == 'M' ? 20 : suffix == 'g' || suffix == 'G' ? 30 : 0;
        if (shift) command[length - 1] = '\0';
    }
    int parsed = cgroup_parse_decimal(command, &bytes);
    if (parsed < 0) return parsed;
    if (bytes > (UINT64_MAX >> shift)) return -EINVAL;
    *pages = (bytes << shift) / PAGE_BYTES;
    return 0;
}

static void current_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, load(&cgroup->memory.usage)); }
static void peak_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, load(&cgroup->memory.peak)); }
static void swap_current_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, load(&cgroup->memory.swap_usage)); }
static void minimum_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, cgroup->memory.minimum); }
static void low_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, cgroup->memory.low); }
static void high_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, cgroup->memory.high); }
static void maximum_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, cgroup->memory.maximum); }
static void swap_maximum_show(cgroup_t *cgroup, cgroup_text_t *text) { bytes_show(text, cgroup->memory.swap_maximum); }

static void line_append(cgroup_text_t *text, const char *name, uint64_t value) {
    cgroup_text_append(text, name);
    cgroup_text_append(text, " ");
    cgroup_text_append_decimal(text, value);
    cgroup_text_append(text, "\n");
}

static void events_show(cgroup_t *cgroup, cgroup_text_t *text) {
    for (uint32_t event = 0; event < MEMORY_EVENT_COUNT; event++) line_append(text, event_names[event], load(&cgroup->memory.events[event]));
}

static void swap_events_show(cgroup_t *cgroup, cgroup_text_t *text) {
    line_append(text, "max", load(&cgroup->memory.swap_events_maximum));
    line_append(text, "fail", load(&cgroup->memory.swap_events_failed));
}

static void stat_show(cgroup_t *cgroup, cgroup_text_t *text) {
    line_append(text, "anon", load(&cgroup->memory.anonymous) * PAGE_BYTES);
    line_append(text, "file", load(&cgroup->memory.file) * PAGE_BYTES);
}

static void oom_group_show(cgroup_t *cgroup, cgroup_text_t *text) { cgroup_text_append(text, cgroup->memory.oom_group ? "1\n" : "0\n"); }

static int oom_group_write(cgroup_t *cgroup, char *command) {
    uint64_t value;
    int parsed = cgroup_parse_decimal(command, &value);
    if (parsed < 0) return parsed;
    if (value > 1) return -ERANGE;
    cgroup->memory.oom_group = (int)value;
    return 0;
}

static int minimum_write(cgroup_t *cgroup, char *command) {
    uint64_t pages;
    int parsed = pages_parse(command, &pages);
    if (parsed < 0) return parsed;
    protection_set(cgroup, cgroup->memory.low, pages);
    return 0;
}

static int low_write(cgroup_t *cgroup, char *command) {
    uint64_t pages;
    int parsed = pages_parse(command, &pages);
    if (parsed < 0) return parsed;
    protection_set(cgroup, pages, cgroup->memory.minimum);
    return 0;
}

/* Linux memory_high_write: reclaims down to the new limit but never kills. */
static int high_write(cgroup_t *cgroup, char *command) {
    uint64_t pages;
    int parsed = pages_parse(command, &pages);
    if (parsed < 0) return parsed;
    cgroup->memory.high = pages;
    for (uint64_t usage = load(&cgroup->memory.usage); usage > pages; usage = load(&cgroup->memory.usage))
        if (!reclaim_group(cgroup, usage - pages)) break;
    return 0;
}

/* Linux memory_max_write: reclaims down to the new limit, then kills inside the cgroup what stays above it. */
static int maximum_write(cgroup_t *cgroup, char *command) {
    uint64_t pages;
    int parsed = pages_parse(command, &pages);
    if (parsed < 0) return parsed;
    cgroup->memory.maximum = pages;
    for (uint32_t stalls = 0; stalls < RECLAIM_STALLS; ) {
        uint64_t usage = load(&cgroup->memory.usage);
        if (usage <= pages) break;
        if (reclaim_group(cgroup, usage - pages)) continue;
        stalls++;
        event_raise(cgroup, MEMORY_EVENT_OOM);
        if (!linux_out_of_memory_group(cgroup)) break;
    }
    return 0;
}

static int swap_maximum_write(cgroup_t *cgroup, char *command) {
    uint64_t pages;
    int parsed = pages_parse(command, &pages);
    if (parsed < 0) return parsed;
    cgroup->memory.swap_maximum = pages;
    return 0;
}

/* memory.reclaim: asks the kernel to reclaim that many bytes from the cgroup; -EAGAIN when it frees less. */
static int reclaim_write(cgroup_t *cgroup, char *command) {
    uint64_t pages;
    int parsed = pages_parse(command, &pages);
    if (parsed < 0) return parsed;
    if (pages == CGROUP_LIMIT_MAXIMUM) return -EINVAL;
    return reclaim_group(cgroup, pages) >= pages ? 0 : -EAGAIN;
}

static void memory_disable(cgroup_t *cgroup) {
    cgroup->memory.maximum = cgroup->memory.high = cgroup->memory.swap_maximum = CGROUP_LIMIT_MAXIMUM;
    cgroup->memory.oom_group = 0;
    protection_set(cgroup, 0, 0);
}

static const cgroup_file_t memory_files[] = {
    { "memory.current",      CGROUP_FILE_NOT_ON_ROOT,                                  current_show,      NULL },
    { "memory.peak",         CGROUP_FILE_NOT_ON_ROOT,                                  peak_show,         NULL },
    { "memory.min",          CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       minimum_show,      minimum_write },
    { "memory.low",          CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       low_show,          low_write },
    { "memory.high",         CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       high_show,         high_write },
    { "memory.max",          CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       maximum_show,      maximum_write },
    { "memory.reclaim",      CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       NULL,              reclaim_write },
    { "memory.events",       CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_NOTIFY(CGROUP_NOTIFY_MEMORY_EVENTS), events_show, NULL },
    { "memory.stat",         CGROUP_FILE_NOT_ON_ROOT,                                  stat_show,         NULL },
    { "memory.oom.group",    CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       oom_group_show,    oom_group_write },
    { "memory.swap.current", CGROUP_FILE_NOT_ON_ROOT,                                  swap_current_show, NULL },
    { "memory.swap.max",     CGROUP_FILE_NOT_ON_ROOT | CGROUP_FILE_LOCKS_ITSELF,       swap_maximum_show, swap_maximum_write },
    { "memory.swap.events",  CGROUP_FILE_NOT_ON_ROOT,                                  swap_events_show,  NULL },
};

const cgroup_controller_t cgroup_memory_controller = {
    .name = "memory", .files = memory_files, .file_count = sizeof(memory_files) / sizeof(memory_files[0]),
    .disable = memory_disable,
};
