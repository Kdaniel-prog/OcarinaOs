/* kernel/compatibility/linux/cgroup/controllers/cgroup_io.c - the cgroup v2 io controller: io.stat counts block I/O, io.max throttles by sleeping, io.weight shares a disk by fair queueing; see docs/kernel/linux-abi.md ("cgroup v2"). */
#include "compatibility/linux/cgroup/cgroup_internal.h"
#include "core/panic/panic.h"
#include "block/block.h"
#include "vfs/vfs.h"
#include "lib/data_structures/balanced_tree.h"
#include "lib/locks/sleep_lock.h"
#include "mm/heap/heap.h"
#include "sched/sched.h"
#include "hal/platform/time/system_timer.h"

#define IO_WEIGHT_DEFAULT   100
#define IO_WEIGHT_MINIMUM   1
#define IO_WEIGHT_MAXIMUM   10000
#define IO_ENTRY_FIRST_SIZE 4
#define LIMIT_COUNT         4
#define HWEIGHT_ONE         (1u << 16)   /* a share of the whole disk, fixed point */
#define REQUEST_COST_BASE   4096         /* bytes a request costs besides its data: the command and seek overhead */
#define IDLE_NANOSECONDS    8000000      /* how long a disk waits for the cgroup that is entitled to the next request (Linux BFQ slice_idle) */
#define LINGER_NANOSECONDS  IDLE_NANOSECONDS   /* a flow stays in the weight sums this long after its last request */
#define LINGER_SLOTS        16           /* lingering flows per disk; a flow that finds no slot leaves the sums at once */

static const char *const limit_keys[LIMIT_COUNT] = { "rbps", "wbps", "riops", "wiops" };

/* Every cgroup's io entries and every disk's fair queue, and process->cgroup loads for I/O; dropped before any sleep (docs/kernel/linux-abi.md, "cgroup v2"). */
static sleep_lock_t io_lock = SLEEP_LOCK_INITIALIZER;
static wait_queue_t io_requests_drained = WAIT_QUEUE_INITIALIZER;   /* a cgroup's last weighted request ended */

/* ── Per-device entries, sorted by device number ─────────────────────── */

/* Index of the first entry whose device is not below device. */
static uint32_t entry_position(const cgroup_io_t *io, uint32_t device) {
    uint32_t low = 0, high = io->entry_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (io->entries[middle].device < device) low = middle + 1;
        else high = middle;
    }
    return low;
}

static cgroup_io_entry_t *entry_find(const cgroup_io_t *io, uint32_t device) {
    uint32_t position = entry_position(io, device);
    return position < io->entry_count && io->entries[position].device == device ? &io->entries[position] : NULL;
}

static int entries_reserve(cgroup_io_t *io) {
    if (io->entry_count < io->entry_capacity) return 1;
    uint32_t capacity = io->entry_capacity ? io->entry_capacity * 2 : IO_ENTRY_FIRST_SIZE;
    cgroup_io_entry_t *entries = kmalloc(capacity * sizeof(cgroup_io_entry_t));
    if (!entries) return 0;
    if (io->entry_count) memory_copy(entries, io->entries, io->entry_count * sizeof(cgroup_io_entry_t));
    kfree(io->entries);
    io->entries = entries;
    io->entry_capacity = capacity;
    return 1;
}

static cgroup_io_entry_t *entry_obtain(cgroup_io_t *io, uint32_t device) {
    cgroup_io_entry_t *found = entry_find(io, device);
    if (found || !entries_reserve(io)) return found;
    uint32_t position = entry_position(io, device);
    memory_move(&io->entries[position + 1], &io->entries[position], (io->entry_count - position) * sizeof(cgroup_io_entry_t));
    cgroup_io_entry_t *entry = &io->entries[position];
    memory_set(entry, 0, sizeof(*entry));
    entry->device = device;
    for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++) entry->maximum[limit] = CGROUP_LIMIT_MAXIMUM;
    io->entry_count++;
    return entry;
}

static void lingering_forget(cgroup_t *cgroup);

static int io_requests_gone(void *context) { return __atomic_load_n(&((cgroup_t *)context)->io.requests, __ATOMIC_ACQUIRE) == 0; }

/* Waits for the cgroup's weighted requests, which hold no cgroup reference; a request starts only under io_lock from process->cgroup, which no longer names it. */
void cgroup_io_release(cgroup_t *cgroup) {
    sleep_lock_acquire(&io_lock);
    while (!io_requests_gone(cgroup)) {
        sleep_lock_release(&io_lock);
        wait_queue_wait(&io_requests_drained, io_requests_gone, cgroup);
        sleep_lock_acquire(&io_lock);
    }
    lingering_forget(cgroup);
    kfree(cgroup->io.entries);
    cgroup->io = (cgroup_io_t){ .default_weight = IO_WEIGHT_DEFAULT };
    sleep_lock_release(&io_lock);
}

/* ── Accounting: the block layer reports every completed transfer ───── */

/* Charged to the cgroup of the calling process (write-back by kernel threads goes to the root) and every ancestor with io enabled. */
static void io_charge(uint32_t disk_number, int is_write, uint64_t bytes) {
    linux_process_t *process = linux_current_process();
    sleep_lock_acquire(&io_lock);
    for (cgroup_t *cgroup = process ? process->cgroup : cgroup_root(); cgroup; cgroup = cgroup->parent) {
        if (!(cgroup->controllers & (1u << CGROUP_CONTROLLER_IO))) continue;
        cgroup_io_entry_t *entry = entry_obtain(&cgroup->io, disk_number);
        if (!entry) continue;
        if (is_write) { entry->bytes_written += bytes; entry->operations_written++; }
        else { entry->bytes_read += bytes; entry->operations_read++; }
    }
    sleep_lock_release(&io_lock);
}

/* ── io.max: each limit admits one request per cost/rate seconds (a virtual-time schedule); the caller sleeps until its slot ── */

static uint64_t limit_slot(cgroup_io_entry_t *entry, uint32_t limit, uint64_t cost, uint64_t now) {
    uint64_t rate = entry->maximum[limit] ? entry->maximum[limit] : 1;
    uint64_t start = entry->next_free[limit] > now ? entry->next_free[limit] : now;
    entry->next_free[limit] = start + cost * 1000000000ull / rate;
    return start;
}

static uint64_t slot_reserve(cgroup_t *cgroup, uint32_t disk_number, int is_write, uint64_t bytes) {
    cgroup_io_entry_t *entry = entry_find(&cgroup->io, disk_number);
    uint64_t now = system_timer_nanoseconds(), slot = now;
    if (!entry) return slot;
    uint32_t bytes_limit = is_write ? 1 : 0, operations_limit = is_write ? 3 : 2;
    if (entry->maximum[bytes_limit] != CGROUP_LIMIT_MAXIMUM) slot = limit_slot(entry, bytes_limit, bytes, now);
    if (entry->maximum[operations_limit] != CGROUP_LIMIT_MAXIMUM) {
        uint64_t operation_slot = limit_slot(entry, operations_limit, 1, now);
        if (operation_slot > slot) slot = operation_slot;
    }
    return slot;
}

/* Every cgroup from the caller's up to the root with io enabled limits the request; the latest slot wins. */
static void rate_limit_wait(linux_process_t *process, uint32_t disk_number, int is_write, uint64_t bytes) {
    uint64_t slot = 0;
    sleep_lock_acquire(&io_lock);
    for (cgroup_t *cgroup = process->cgroup; cgroup; cgroup = cgroup->parent) {
        if (!(cgroup->controllers & (1u << CGROUP_CONTROLLER_IO))) continue;
        uint64_t cgroup_slot = slot_reserve(cgroup, disk_number, is_write, bytes);
        if (cgroup_slot > slot) slot = cgroup_slot;
    }
    sleep_lock_release(&io_lock);
    while (system_timer_nanoseconds() < slot) sched_block_current(slot);
}

/* ── io.weight: start-time fair queueing between the cgroups that have requests for a disk ── */

/* One request waiting for its disk, on the waiting thread's stack. */
typedef struct io_request {
    balanced_tree_node_t node;
    uint64_t             start_tag, finish_tag, sequence;
    thread_t            *thread;
    cgroup_t            *cgroup;     /* the cgroup that competes for the request, counted in its io.requests */
    int                  admitted;
} io_request_t;

/* A flow whose last request finished less than LINGER_NANOSECONDS ago; it holds one active reference, not a cgroup reference. */
typedef struct io_linger {
    cgroup_t *cgroup;
    uint64_t  until;
} io_linger_t;

/* The state of one disk: the request being served and the queue of the others, smallest start tag first. */
typedef struct io_disk {
    uint32_t        disk_number;
    int             in_service;
    uint64_t        virtual_time;    /* the start tag of the request in service, the finish tag of the last one when idle */
    uint64_t        service_finish;
    uint64_t        next_sequence;
    cgroup_t       *service_cgroup;
    cgroup_t       *reserved_cgroup;   /* the disk idles for this cgroup's next request until reserved_until; compared, never dereferenced */
    uint64_t        reserved_until;
    uint64_t        reserved_start;    /* the start tag the reserved cgroup's next request will get */
    balanced_tree_t waiting;
    io_linger_t     lingering[LINGER_SLOTS];
} io_disk_t;

static io_disk_t *io_disks[BLOCK_DEVICE_MAXIMUM];   /* by registration order of the first request; blocks never leave the table */

static int request_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const io_request_t *left = BALANCED_TREE_ENTRY(first, io_request_t, node), *right = BALANCED_TREE_ENTRY(second, io_request_t, node);
    return left->start_tag != right->start_tag ? left->start_tag < right->start_tag : left->sequence < right->sequence;
}

static io_disk_t *disk_obtain(uint32_t disk_number) {
    uint32_t free_slot = BLOCK_DEVICE_MAXIMUM;
    for (uint32_t index = 0; index < BLOCK_DEVICE_MAXIMUM; index++) {
        if (!io_disks[index]) { if (free_slot == BLOCK_DEVICE_MAXIMUM) free_slot = index; continue; }
        if (io_disks[index]->disk_number == disk_number) return io_disks[index];
    }
    io_disk_t *disk = free_slot < BLOCK_DEVICE_MAXIMUM ? kmalloc(sizeof(*disk)) : NULL;
    if (!disk) return NULL;
    memory_set(disk, 0, sizeof(*disk));
    disk->disk_number = disk_number;
    disk->waiting.less = request_less;
    io_disks[free_slot] = disk;
    return disk;
}

static uint32_t entry_weight(const cgroup_t *cgroup, const cgroup_io_entry_t *entry) {
    return entry->weight ? entry->weight : cgroup->io.default_weight;
}

/* The cgroup that competes for the caller's requests: the nearest one with io enabled; NULL at the root, which is not weighted. */
static cgroup_t *weighted_entity(const linux_process_t *process) {
    for (cgroup_t *cgroup = process->cgroup; cgroup && cgroup->parent; cgroup = cgroup->parent)
        if (cgroup->controllers & (1u << CGROUP_CONTROLLER_IO)) return cgroup;
    return NULL;
}

/* Entries for the whole chain to the root exist before any count changes, so the counts cannot end up half updated. */
static int chain_prepare(cgroup_t *leaf, uint32_t disk_number) {
    for (cgroup_t *cgroup = leaf; cgroup; cgroup = cgroup->parent)
        if (!entry_obtain(&cgroup->io, disk_number)) return 0;
    return 1;
}

/* chain_prepare allocates all entries before admission. They live until the cgroup is released. */
static cgroup_io_entry_t *active_entry(const cgroup_io_t *io, uint32_t disk_number) {
    cgroup_io_entry_t *entry = entry_find(io, disk_number);
    if (!entry) kernel_panic("missing active cgroup I/O entry for disk %u", disk_number);
    return entry;
}

static void flow_activate(cgroup_t *leaf, uint32_t disk_number) {
    for (cgroup_t *cgroup = leaf; cgroup->parent; cgroup = cgroup->parent) {
        cgroup_io_entry_t *entry = active_entry(&cgroup->io, disk_number);
        if (entry->active_references++) return;
        entry->active_weight = entry_weight(cgroup, entry);
        active_entry(&cgroup->parent->io, disk_number)->child_active_weight_sum += entry->active_weight;
    }
}

static void flow_deactivate(cgroup_t *leaf, uint32_t disk_number) {
    for (cgroup_t *cgroup = leaf; cgroup->parent; cgroup = cgroup->parent) {
        cgroup_io_entry_t *entry = active_entry(&cgroup->io, disk_number);
        if (--entry->active_references) return;
        active_entry(&cgroup->parent->io, disk_number)->child_active_weight_sum -= entry->active_weight;
    }
}

/* Flows whose window has passed leave the weight sums. */
static void lingering_expire(io_disk_t *disk, uint64_t now) {
    for (uint32_t slot = 0; slot < LINGER_SLOTS; slot++) {
        io_linger_t *linger = &disk->lingering[slot];
        if (!linger->cgroup || now < linger->until) continue;
        flow_deactivate(linger->cgroup, disk->disk_number);
        linger->cgroup = NULL;
    }
}

/* The finished request's flow stays active for a while, so a synchronous reader keeps its share between requests (Linux iocost keeps a cgroup active for a period). */
static void flow_linger(io_disk_t *disk, cgroup_t *served, uint64_t now) {
    io_linger_t *free_slot = NULL;
    for (uint32_t slot = 0; slot < LINGER_SLOTS; slot++) {
        io_linger_t *linger = &disk->lingering[slot];
        if (linger->cgroup == served) {
            linger->until = now + LINGER_NANOSECONDS;
            flow_deactivate(served, disk->disk_number);
            return;
        }
        if (!linger->cgroup && !free_slot) free_slot = linger;
    }
    if (!free_slot) { flow_deactivate(served, disk->disk_number); return; }
    *free_slot = (io_linger_t){ served, now + LINGER_NANOSECONDS };
}

/* A cgroup being freed leaves every disk's lingering flows. */
static void lingering_forget(cgroup_t *cgroup) {
    for (uint32_t index = 0; index < BLOCK_DEVICE_MAXIMUM; index++) {
        io_disk_t *disk = io_disks[index];
        for (uint32_t slot = 0; disk && slot < LINGER_SLOTS; slot++) {
            if (disk->lingering[slot].cgroup != cgroup) continue;
            flow_deactivate(cgroup, disk->disk_number);
            disk->lingering[slot].cgroup = NULL;
        }
    }
}

/* The share of the disk the leaf is entitled to now: the product of its fraction among the active siblings on each level. */
static uint64_t hierarchical_weight(cgroup_t *leaf, uint32_t disk_number) {
    uint64_t share = HWEIGHT_ONE;
    for (cgroup_t *cgroup = leaf; cgroup->parent; cgroup = cgroup->parent) {
        const cgroup_io_entry_t *entry = active_entry(&cgroup->io, disk_number);
        share = share * entry->active_weight / active_entry(&cgroup->parent->io, disk_number)->child_active_weight_sum;
    }
    return share ? share : 1;
}

static void disk_serve(io_disk_t *disk, io_request_t *request) {
    disk->in_service = 1;
    disk->virtual_time = request->start_tag;
    disk->service_finish = request->finish_tag;
    disk->service_cgroup = request->cgroup;
}

/* Fair queueing tags: a request starts at the later of the disk's virtual time and its cgroup's last finish, and costs bytes divided by the share. */
static void request_tag(io_request_t *request, const io_disk_t *disk, uint64_t bytes) {
    uint32_t disk_number = disk->disk_number;
    cgroup_io_entry_t *entry = active_entry(&request->cgroup->io, disk_number);
    request->start_tag = entry->virtual_finish > disk->virtual_time ? entry->virtual_finish : disk->virtual_time;
    request->finish_tag = request->start_tag + (bytes + REQUEST_COST_BASE) * HWEIGHT_ONE / hierarchical_weight(request->cgroup, disk_number);
    entry->virtual_finish = request->finish_tag;
}

/* The disk is idle for another cgroup's next request, which that cgroup's tags entitle it to go before this one. */
static int disk_reserved_against(const io_disk_t *disk, const io_request_t *request, uint64_t now) {
    return disk->reserved_cgroup && disk->reserved_cgroup != request->cgroup && now < disk->reserved_until && disk->reserved_start <= request->start_tag;
}

/* The waiting request leaves the queue and takes the disk (the caller holds the request or the queue entry). */
static void disk_dispatch(io_disk_t *disk, io_request_t *request) {
    balanced_tree_remove(&disk->waiting, &request->node);
    disk->reserved_cgroup = NULL;
    disk_serve(disk, request);
}

/* Sleeps, without io_lock, until the request has the disk: another request finishing hands it over, or a reservation for someone else lapses. */
static void request_wait(io_disk_t *disk, io_request_t *request) {
    while (!__atomic_load_n(&request->admitted, __ATOMIC_ACQUIRE)) {
        uint64_t now = system_timer_nanoseconds();
        int first = balanced_tree_first(&disk->waiting) == &request->node;
        if (first && !disk->in_service && !disk_reserved_against(disk, request, now)) {
            disk_dispatch(disk, request);
            return;
        }
        uint64_t deadline = !disk->in_service && disk->reserved_cgroup ? disk->reserved_until : 0;
        sleep_lock_release(&io_lock);
        sched_block_current(deadline);   /* the wake permit covers a hand-over between the release and the block */
        sleep_lock_acquire(&io_lock);
    }
}

/* 1 when the request holds the disk (a request of the root, or when nothing can be allocated, runs unweighted). */
static int weight_admit(linux_process_t *process, uint32_t disk_number, uint64_t bytes) {
    sleep_lock_acquire(&io_lock);
    cgroup_t *leaf = weighted_entity(process);
    io_disk_t *disk = leaf ? disk_obtain(disk_number) : NULL;
    if (!disk || !chain_prepare(leaf, disk_number)) {
        sleep_lock_release(&io_lock);
        return 0;
    }
    io_request_t request = { .thread = sched_current(), .cgroup = leaf, .sequence = disk->next_sequence++ };
    lingering_expire(disk, system_timer_nanoseconds());
    __atomic_add_fetch(&leaf->io.requests, 1, __ATOMIC_RELAXED);
    flow_activate(leaf, disk_number);
    request_tag(&request, disk, bytes);
    if (!disk->in_service && !disk_reserved_against(disk, &request, system_timer_nanoseconds())) {
        disk->reserved_cgroup = NULL;
        disk_serve(disk, &request);
    } else {
        balanced_tree_insert(&disk->waiting, &request.node);
        request_wait(disk, &request);
    }
    sleep_lock_release(&io_lock);
    return 1;
}

/* The request in service is done: the waiting request with the smallest start tag takes the disk, unless the cgroup just served is entitled to it.
   The disk always idles a moment for the served cgroup, so a synchronous reader is not overtaken while it prepares its next request (BFQ slice_idle). */
static void weight_finish(uint32_t disk_number) {
    sleep_lock_acquire(&io_lock);
    io_disk_t *disk = disk_obtain(disk_number);
    if (!disk || !disk->in_service) kernel_panic("unexpected I/O completion for disk %u", disk_number);
    cgroup_t *served = disk->service_cgroup;
    uint64_t now = system_timer_nanoseconds();
    lingering_expire(disk, now);
    flow_linger(disk, served, now);
    balanced_tree_node_t *first = balanced_tree_first(&disk->waiting);
    io_request_t *next = first ? BALANCED_TREE_ENTRY(first, io_request_t, node) : NULL;
    disk->in_service = 0;
    disk->reserved_cgroup = served;
    disk->reserved_until = now + IDLE_NANOSECONDS;
    disk->reserved_start = active_entry(&served->io, disk_number)->virtual_finish;
    if (!next) {
        if (disk->service_finish > disk->virtual_time) disk->virtual_time = disk->service_finish;
    } else if (disk_reserved_against(disk, next, now)) {
        sched_wake(next->thread);   /* it sleeps again, until the reservation lapses */
    } else {
        disk_dispatch(disk, next);
        __atomic_store_n(&next->admitted, 1, __ATOMIC_RELEASE);
        sched_wake(next->thread);
    }
    int drained = __atomic_sub_fetch(&served->io.requests, 1, __ATOMIC_RELEASE) == 0;
    sleep_lock_release(&io_lock);
    if (drained) wait_queue_wake_all(&io_requests_drained);
}

static int io_throttle(uint32_t disk_number, int is_write, uint64_t bytes) {
    linux_process_t *process = linux_current_process();
    if (!process) return 0;
    rate_limit_wait(process, disk_number, is_write, bytes);
    return weight_admit(process, disk_number, bytes);
}

void cgroup_io_initialize(void) {
    static const block_accounting_hooks_t hooks = { .throttle = io_throttle, .charge = io_charge, .finish = weight_finish };
    block_set_accounting_hooks(&hooks);
}

/* ── Text ────────────────────────────────────────────────────────────── */

static void device_append(cgroup_text_t *text, uint32_t device) {
    cgroup_text_append_decimal(text, vfs_device_major(device));
    cgroup_text_append(text, ":");
    cgroup_text_append_decimal(text, vfs_device_minor(device));
}

static void key_append(cgroup_text_t *text, const char *key, uint64_t value) {
    cgroup_text_append(text, " ");
    cgroup_text_append(text, key);
    cgroup_text_append(text, "=");
    cgroup_text_append_limit(text, value);
}

static int limits_unset(const cgroup_io_entry_t *entry) {
    for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++) if (entry->maximum[limit] != CGROUP_LIMIT_MAXIMUM) return 0;
    return 1;
}

static void stat_show(cgroup_t *cgroup, cgroup_text_t *text) {
    sleep_lock_acquire(&io_lock);
    for (uint32_t index = 0; index < cgroup->io.entry_count; index++) {
        const cgroup_io_entry_t *entry = &cgroup->io.entries[index];
        device_append(text, entry->device);
        key_append(text, "rbytes", entry->bytes_read);
        key_append(text, "wbytes", entry->bytes_written);
        key_append(text, "rios", entry->operations_read);
        key_append(text, "wios", entry->operations_written);
        key_append(text, "dbytes", 0);
        key_append(text, "dios", 0);
        cgroup_text_append(text, "\n");
    }
    sleep_lock_release(&io_lock);
}

static void weight_show(cgroup_t *cgroup, cgroup_text_t *text) {
    sleep_lock_acquire(&io_lock);
    cgroup_text_append(text, "default ");
    cgroup_text_append_decimal(text, cgroup->io.default_weight);
    cgroup_text_append(text, "\n");
    for (uint32_t index = 0; index < cgroup->io.entry_count; index++) {
        if (!cgroup->io.entries[index].weight) continue;
        device_append(text, cgroup->io.entries[index].device);
        cgroup_text_append(text, " ");
        cgroup_text_append_decimal(text, cgroup->io.entries[index].weight);
        cgroup_text_append(text, "\n");
    }
    sleep_lock_release(&io_lock);
}

static void maximum_show(cgroup_t *cgroup, cgroup_text_t *text) {
    sleep_lock_acquire(&io_lock);
    for (uint32_t index = 0; index < cgroup->io.entry_count; index++) {
        const cgroup_io_entry_t *entry = &cgroup->io.entries[index];
        if (limits_unset(entry)) continue;
        device_append(text, entry->device);
        for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++) key_append(text, limit_keys[limit], entry->maximum[limit]);
        cgroup_text_append(text, "\n");
    }
    sleep_lock_release(&io_lock);
}

/* ── Writes ──────────────────────────────────────────────────────────── */

/* "MAJOR:MINOR" of a block device that exists; a disk's partitions share the disk's entry. */
static int device_parse(char *word, uint32_t *device) {
    char *colon = word;
    while (*colon && *colon != ':') colon++;
    if (*colon != ':') return -EINVAL;
    *colon = '\0';
    uint64_t major, minor;
    if (cgroup_parse_decimal(word, &major) < 0 || cgroup_parse_decimal(colon + 1, &minor) < 0) return -EINVAL;
    *device = vfs_device_encode((uint32_t)major, (uint32_t)minor);
    for (int index = 0; index < block_device_count(); index++) {
        const block_device_t *known = block_device_at(index);
        if (known && !known->parent && known->device.device_number == *device) return 0;
    }
    return -ENODEV;
}

/* A new weight counts at once for an active flow (a lingering reader may stay active for a long time). */
static void active_weights_refresh(cgroup_t *cgroup) {
    for (uint32_t index = 0; cgroup->parent && index < cgroup->io.entry_count; index++) {
        cgroup_io_entry_t *entry = &cgroup->io.entries[index];
        if (!entry->active_references) continue;
        cgroup_io_entry_t *parent = active_entry(&cgroup->parent->io, entry->device);
        parent->child_active_weight_sum = parent->child_active_weight_sum - entry->active_weight + entry_weight(cgroup, entry);
        entry->active_weight = entry_weight(cgroup, entry);
    }
}

/* Linux blkg_conf_prep: "default N", a bare N (the default), or "MAJOR:MINOR N" with "default" removing the override. */
static int weight_write(cgroup_t *cgroup, char *command) {
    char *first = cgroup_word_take(&command), *second = cgroup_word_take(&command);
    int per_device = *second && cgroup_name_compare(first, "default") != 0;
    char *value_text = *second ? second : first;
    uint32_t device = 0;
    int result = per_device ? device_parse(first, &device) : 0;
    if (result < 0) return result;
    uint64_t weight = 0;
    int is_default = cgroup_name_compare(value_text, "default") == 0;
    if (!is_default && (cgroup_parse_decimal(value_text, &weight) < 0 || weight < IO_WEIGHT_MINIMUM || weight > IO_WEIGHT_MAXIMUM)) return -EINVAL;
    sleep_lock_acquire(&io_lock);
    cgroup_io_entry_t *entry = per_device ? entry_obtain(&cgroup->io, device) : NULL;
    if (!per_device) cgroup->io.default_weight = is_default ? IO_WEIGHT_DEFAULT : (uint32_t)weight;
    else if (entry) entry->weight = (uint32_t)weight;
    if (!per_device || entry) active_weights_refresh(cgroup);
    sleep_lock_release(&io_lock);
    return !per_device || entry ? 0 : -ENOMEM;
}

static int limit_assign(cgroup_io_entry_t *entry, char *pair) {
    char *equals = pair;
    while (*equals && *equals != '=') equals++;
    if (*equals != '=') return -EINVAL;
    *equals = '\0';
    uint64_t value;
    if (cgroup_parse_limit(equals + 1, &value) < 0) return -EINVAL;
    for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++)
        if (cgroup_name_compare(pair, limit_keys[limit]) == 0) { entry->maximum[limit] = value; return 0; }
    return -EINVAL;
}

/* Linux tg_set_limit: "MAJOR:MINOR rbps=N wbps=N riops=N wiops=N" with any subset; "max" removes a limit. */
static int maximum_write(cgroup_t *cgroup, char *command) {
    uint32_t device;
    int result = device_parse(cgroup_word_take(&command), &device);
    if (result < 0) return result;
    cgroup_io_entry_t scratch;
    sleep_lock_acquire(&io_lock);
    cgroup_io_entry_t *existing = entry_find(&cgroup->io, device);
    if (existing) scratch = *existing;
    else for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++) scratch.maximum[limit] = CGROUP_LIMIT_MAXIMUM;
    for (char *pair = cgroup_word_take(&command); *pair && result == 0; pair = cgroup_word_take(&command)) result = limit_assign(&scratch, pair);
    cgroup_io_entry_t *entry = result == 0 ? entry_obtain(&cgroup->io, device) : NULL;
    if (entry) for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++) entry->maximum[limit] = scratch.maximum[limit];
    else if (result == 0) result = -ENOMEM;
    sleep_lock_release(&io_lock);
    return result;
}

static void io_enable(cgroup_t *cgroup) {
    sleep_lock_acquire(&io_lock);
    cgroup->io.default_weight = IO_WEIGHT_DEFAULT;
    sleep_lock_release(&io_lock);
}

/* Settings and counters start over; the entries stay, because requests of the fair queue may still refer to them. */
static void io_disable(cgroup_t *cgroup) {
    sleep_lock_acquire(&io_lock);
    cgroup->io.default_weight = IO_WEIGHT_DEFAULT;
    for (uint32_t index = 0; index < cgroup->io.entry_count; index++) {
        cgroup_io_entry_t *entry = &cgroup->io.entries[index];
        entry->weight = 0;
        memory_set(entry->next_free, 0, sizeof(entry->next_free));
        entry->bytes_read = entry->bytes_written = entry->operations_read = entry->operations_written = 0;
        for (uint32_t limit = 0; limit < LIMIT_COUNT; limit++) entry->maximum[limit] = CGROUP_LIMIT_MAXIMUM;
    }
    active_weights_refresh(cgroup);
    sleep_lock_release(&io_lock);
}

static const cgroup_file_t io_files[] = {
    { "io.stat",   0,                       stat_show,    NULL },
    { "io.weight", CGROUP_FILE_NOT_ON_ROOT, weight_show,  weight_write },
    { "io.max",    CGROUP_FILE_NOT_ON_ROOT, maximum_show, maximum_write },
};

const cgroup_controller_t cgroup_io_controller = {
    .name = "io", .files = io_files, .file_count = sizeof(io_files) / sizeof(io_files[0]),
    .enable = io_enable, .disable = io_disable,
};
