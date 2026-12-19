/* kernel/compatibility/linux/cgroup/controllers/cgroup_cpuset.c — the cgroup v2 cpuset controller: cpuset.cpus, cpuset.mems, their effective values and partitions; see docs/kernel/scheduler.md ("cpuset"). */
#include "compatibility/linux/cgroup/cgroup_internal.h"
#include "compatibility/linux/process/process_lock.h"

#define ALL_CPUS         UINT64_MAX
#define CPU_COUNT_LIMIT  64

static const char *const partition_names[] = { "member", "root", "isolated" };

static uint64_t online_cpus(void) { return sched_online_cpu_mask(); }

/* ── CPU lists: "0-2,5" ──────────────────────────────────────────────── */

static void list_show(cgroup_text_t *text, uint64_t mask) {
    int first = 1;
    for (uint32_t cpu = 0; cpu < CPU_COUNT_LIMIT; cpu++) {
        if (!(mask & (1ULL << cpu))) continue;
        uint32_t last = cpu;
        while (last + 1 < CPU_COUNT_LIMIT && (mask & (1ULL << (last + 1)))) last++;
        if (!first) cgroup_text_append(text, ",");
        cgroup_text_append_decimal(text, cpu);
        if (last > cpu) { cgroup_text_append(text, "-"); cgroup_text_append_decimal(text, last); }
        first = 0;
        cpu = last;
    }
    cgroup_text_append(text, "\n");
}

static int number_take(char **position, uint32_t *value) {
    char *start = *position;
    uint64_t number = 0;
    while (**position >= '0' && **position <= '9') {
        number = number * 10 + (uint64_t)(**position - '0');
        if (number >= CPU_COUNT_LIMIT) return -EINVAL;
        (*position)++;
    }
    if (*position == start) return -EINVAL;
    *value = (uint32_t)number;
    return 0;
}

/* Linux cpulist_parse: comma-separated numbers and first-last ranges; "" is the empty set. */
static int list_parse(char *text, uint64_t *mask) {
    *mask = 0;
    for (char *position = text; *position; ) {
        uint32_t first, last;
        if (number_take(&position, &first) < 0) return -EINVAL;
        last = first;
        if (*position == '-') { position++; if (number_take(&position, &last) < 0 || last < first) return -EINVAL; }
        for (uint32_t cpu = first; cpu <= last; cpu++) *mask |= 1ULL << cpu;
        if (*position == ',') position++;
        else if (*position) return -EINVAL;
    }
    return 0;
}

/* ── Effective CPUs and partitions ───────────────────────────────────── */

/* Why cgroup cannot be a partition root below parent next to the siblings that already took claimed; NULL when it can. */
static const char *partition_refusal(const cgroup_t *cgroup, const cgroup_t *parent, uint64_t claimed) {
    uint64_t requested = cgroup->cpuset.requested_cpus;
    if (parent->parent && !parent->cpuset.partition_valid) return "Parent is not a partition root";
    if (!requested || (requested & ~parent->cpuset.available_cpus & online_cpus())) return "Invalid cpu list in cpuset.cpus";
    if (requested & claimed) return "Cpu list in cpuset.cpus not exclusive";
    if (!(parent->cpuset.available_cpus & ~(claimed | requested) & online_cpus()) && (!parent->parent || parent->process_count))
        return "Parent unable to distribute cpu downstream";
    return NULL;
}

/* The threads of every process of cgroup run on its effective CPUs. */
static void members_apply(const cgroup_t *cgroup) {
    for (const linux_process_t *process = cgroup->processes; process; process = process->cgroup_next) cgroup_cpuset_apply_process(process);
}

/* Hands parent's available CPUs down: partition children take theirs first, the rest is parent's own and what its members inherit. */
static void subtree_recompute(cgroup_t *parent) {
    uint64_t claimed = 0;
    uint32_t id = 0;
    for (cgroup_t *child = id_table_next(&parent->children_by_id, &id); child; id++, child = id_table_next(&parent->children_by_id, &id)) {
        cgroup_cpuset_t *cpuset = &child->cpuset;
        cpuset->invalid_reason = cpuset->partition == CPUSET_MEMBER ? NULL : partition_refusal(child, parent, claimed);
        cpuset->partition_valid = cpuset->partition != CPUSET_MEMBER && !cpuset->invalid_reason;
        if (cpuset->partition_valid) claimed |= cpuset->requested_cpus;
    }
    uint64_t previous = parent->cpuset.effective_cpus;
    parent->cpuset.effective_cpus = parent->cpuset.available_cpus & ~claimed;
    if (parent->cpuset.effective_cpus != previous) members_apply(parent);
    id = 0;
    for (cgroup_t *child = id_table_next(&parent->children_by_id, &id); child; id++, child = id_table_next(&parent->children_by_id, &id)) {
        cgroup_cpuset_t *cpuset = &child->cpuset;
        uint64_t shared = cpuset->requested_cpus & parent->cpuset.effective_cpus & online_cpus();
        cpuset->available_cpus = cpuset->partition_valid ? cpuset->requested_cpus : shared ? cpuset->requested_cpus & parent->cpuset.effective_cpus : parent->cpuset.effective_cpus;
        subtree_recompute(child);
    }
}

void cgroup_cpuset_apply_process(const linux_process_t *process) {
    process_lock_acquire();
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next)
        if (thread->state != THREAD_DEAD) sched_set_cpuset(thread, process->cgroup->cpuset.effective_cpus);
    process_lock_release();
}

void cgroup_cpuset_initialize(cgroup_t *root) { root->cpuset.available_cpus = root->cpuset.effective_cpus = ALL_CPUS; }

void cgroup_cpuset_inherit(cgroup_t *cgroup) {
    cgroup->cpuset.available_cpus = cgroup->cpuset.effective_cpus = cgroup->parent->cpuset.effective_cpus;
}

/* ── Interface files ─────────────────────────────────────────────────── */

static void cpus_show(cgroup_t *cgroup, cgroup_text_t *text) { list_show(text, cgroup->cpuset.requested_cpus); }

static void cpus_effective_show(cgroup_t *cgroup, cgroup_text_t *text) { list_show(text, cgroup->cpuset.effective_cpus & online_cpus()); }

/* A cgroup may not be left without CPUs; a partition that no longer holds is shown "invalid" (Linux partition_is_populated). */
static int cpus_write(cgroup_t *cgroup, char *command) {
    uint64_t mask;
    int parsed = list_parse(command, &mask);
    if (parsed < 0) return parsed;
    if (mask & ~online_cpus()) return -EINVAL;
    uint64_t previous = cgroup->cpuset.requested_cpus;
    cgroup->cpuset.requested_cpus = mask;
    subtree_recompute(cgroup->parent);
    if (!cgroup->cpuset.effective_cpus) {
        cgroup->cpuset.requested_cpus = previous;
        subtree_recompute(cgroup->parent);
        return -EINVAL;
    }
    return 0;
}

/* Linux: cpuset.mems names memory nodes; this kernel has the one node 0. */
static void memory_nodes_show(cgroup_t *cgroup, cgroup_text_t *text) { cgroup_text_append(text, cgroup->cpuset.memory_node_set ? "0\n" : "\n"); }

static void memory_nodes_effective_show(cgroup_t *cgroup, cgroup_text_t *text) {
    (void)cgroup;
    cgroup_text_append(text, "0\n");
}

static int memory_nodes_write(cgroup_t *cgroup, char *command) {
    uint64_t mask;
    int parsed = list_parse(command, &mask);
    if (parsed < 0) return parsed;
    if (mask & ~1ULL) return -EINVAL;
    cgroup->cpuset.memory_node_set = (int)mask;
    return 0;
}

static void partition_show(cgroup_t *cgroup, cgroup_text_t *text) {
    const cgroup_cpuset_t *cpuset = &cgroup->cpuset;
    cgroup_text_append(text, partition_names[cpuset->partition]);
    if (cpuset->partition != CPUSET_MEMBER && !cpuset->partition_valid) {
        cgroup_text_append(text, " invalid (");
        cgroup_text_append(text, cpuset->invalid_reason ? cpuset->invalid_reason : "Invalid parent partition root");
        cgroup_text_append(text, ")");
    }
    cgroup_text_append(text, "\n");
}

static int partition_write(cgroup_t *cgroup, char *command) {
    uint32_t partition = CPUSET_MEMBER;
    while (partition <= CPUSET_ISOLATED && cgroup_name_compare(command, partition_names[partition]) != 0) partition++;
    if (partition > CPUSET_ISOLATED) return -EINVAL;
    uint32_t previous = cgroup->cpuset.partition;
    cgroup->cpuset.partition = partition;
    subtree_recompute(cgroup->parent);
    if (partition == CPUSET_MEMBER || cgroup->cpuset.partition_valid) return 0;
    cgroup->cpuset.partition = previous;
    subtree_recompute(cgroup->parent);
    return -EINVAL;
}

static void cpuset_enable(cgroup_t *cgroup) { cgroup->cpuset.requested_cpus = 0; }

static void cpuset_disable(cgroup_t *cgroup) {
    cgroup->cpuset.requested_cpus = 0;
    cgroup->cpuset.partition = CPUSET_MEMBER;
    cgroup->cpuset.memory_node_set = 0;
    subtree_recompute(cgroup->parent);
}

static const cgroup_file_t cpuset_files[] = {
    { "cpuset.cpus",            CGROUP_FILE_NOT_ON_ROOT, cpus_show,                   cpus_write },
    { "cpuset.cpus.effective",  0,                       cpus_effective_show,         NULL },
    { "cpuset.mems",            CGROUP_FILE_NOT_ON_ROOT, memory_nodes_show,           memory_nodes_write },
    { "cpuset.mems.effective",  0,                       memory_nodes_effective_show, NULL },
    { "cpuset.cpus.partition",  CGROUP_FILE_NOT_ON_ROOT, partition_show,              partition_write },
};

const cgroup_controller_t cgroup_cpuset_controller = {
    .name = "cpuset", .files = cpuset_files, .file_count = sizeof(cpuset_files) / sizeof(cpuset_files[0]),
    .enable = cpuset_enable, .disable = cpuset_disable,
};
