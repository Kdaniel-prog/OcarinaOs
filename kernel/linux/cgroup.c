/* kernel/linux/cgroup.c — cgroup v2 core: the hierarchy, membership, task charges and the cgroup.* files; see docs/linux-abi.md ("cgroup v2"). */
#include "cgroup_internal.h"
#include "../../kernel/mm/heap.h"

#define ALL_CONTROLLERS ((1u << CGROUP_CONTROLLER_COUNT) - 1)

const cgroup_controller_t *const cgroup_controllers[CGROUP_CONTROLLER_COUNT] = { &cgroup_cpu_controller, &cgroup_pids_controller };

static cgroup_t root_cgroup;

cgroup_t *cgroup_root(void) { return &root_cgroup; }

int cgroup_name_compare(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return (int)(uint8_t)*left - (int)(uint8_t)*right;
}

static int name_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return cgroup_name_compare(((const cgroup_name_node_t *)first)->name, ((const cgroup_name_node_t *)second)->name) < 0;
}

static cgroup_t *cgroup_of_name_node(balanced_tree_node_t *node) {
    return node ? BALANCED_TREE_ENTRY(node, cgroup_t, name_node.tree_node) : NULL;
}

cgroup_t *cgroup_child_find(cgroup_t *parent, const char *name) {
    cgroup_name_node_t key = { .name = (char *)name };
    return cgroup_of_name_node(balanced_tree_find(&parent->children_by_name, &key.tree_node));
}

cgroup_t *cgroup_descendant_next(cgroup_t *position, const cgroup_t *subtree) {
    uint32_t id = 0;
    cgroup_t *child = id_table_next(&position->children_by_id, &id);
    if (child) return child;
    while (position != subtree) {
        cgroup_t *parent = position->parent;
        id = position->child_id + 1;
        cgroup_t *sibling = id_table_next(&parent->children_by_id, &id);
        if (sibling) return sibling;
        position = parent;
    }
    return NULL;
}

/* ── Lifetime ────────────────────────────────────────────────────────── */

void cgroup_get(cgroup_t *cgroup) { cgroup->reference_count++; }

static void cgroup_free(cgroup_t *cgroup) {
    cgroup_t *parent = cgroup->parent;
    for (cgroup_t *ancestor = parent; ancestor; ancestor = ancestor->parent) ancestor->dying_descendant_count--;
    sched_group_destroy(&cgroup->cpu);
    kfree(cgroup->name_node.name);
    kfree(cgroup);
    cgroup_put(parent);
}

void cgroup_put(cgroup_t *cgroup) {
    if (--cgroup->reference_count == 0 && cgroup != &root_cgroup && !vnode_in_use(&cgroup->directory)) cgroup_free(cgroup);
}

void cgroup_directory_released(cgroup_t *cgroup) {
    if (cgroup->reference_count == 0 && cgroup != &root_cgroup) cgroup_free(cgroup);
}

static void hierarchy_initialize(cgroup_t *cgroup, cgroup_t *parent) {
    cgroup->parent = parent;
    cgroup->children_by_name = (balanced_tree_t){ .less = name_less };
    cgroup->depth = parent ? parent->depth + 1 : 0;
    cgroup->maximum_depth = cgroup->maximum_descendants = CGROUP_LIMIT_MAXIMUM;
    cgroup->controllers = parent ? parent->subtree_control : ALL_CONTROLLERS;
    cgroup->reference_count = 1;
    cgroup->pids.maximum = CGROUP_LIMIT_MAXIMUM;
    cgroup_directory_initialize(cgroup);
}

/* Linux cgroup_check_hierarchy_limits: every ancestor's cgroup.max.descendants and cgroup.max.depth. */
static int hierarchy_limits_allow(const cgroup_t *parent) {
    uint64_t level = 0;
    for (const cgroup_t *ancestor = parent; ancestor; ancestor = ancestor->parent, level++)
        if (ancestor->descendant_count >= ancestor->maximum_descendants || level >= ancestor->maximum_depth) return 0;
    return 1;
}

static char *name_duplicate(const char *name) {
    uint64_t length = string_length(name);
    char *copy = kmalloc(length + 1);
    if (copy) memory_copy(copy, name, length + 1);
    return copy;
}

static int name_valid(const char *name) {
    for (; *name; name++) if (*name == '\n') return 0;
    return 1;
}

int cgroup_make(cgroup_t *parent, const char *name, cgroup_t **made) {
    if (parent->removed) return -ENOENT;
    if (!name_valid(name)) return -EINVAL;
    if (cgroup_child_find(parent, name) || cgroup_file_name_reserved(name)) return -EEXIST;
    if (!hierarchy_limits_allow(parent)) return -EAGAIN;
    cgroup_t *cgroup = kmalloc(sizeof(cgroup_t));
    char *copy = name_duplicate(name);
    if (!cgroup || !copy) { kfree(cgroup); kfree(copy); return -ENOMEM; }
    memory_set(cgroup, 0, sizeof(cgroup_t));
    if (sched_group_initialize(&cgroup->cpu, &parent->cpu) < 0 || !id_table_allocate(&parent->children_by_id, cgroup, &cgroup->child_id)) {
        sched_group_destroy(&cgroup->cpu);
        kfree(cgroup);
        kfree(copy);
        return -ENOMEM;
    }
    cgroup->name_node.name = copy;
    hierarchy_initialize(cgroup, parent);
    cgroup_get(parent);
    balanced_tree_insert(&parent->children_by_name, &cgroup->name_node.tree_node);
    for (cgroup_t *ancestor = parent; ancestor; ancestor = ancestor->parent) ancestor->descendant_count++;
    for (uint32_t index = 0; index < CGROUP_CONTROLLER_COUNT; index++)
        if ((cgroup->controllers & (1u << index)) && cgroup_controllers[index]->enable) cgroup_controllers[index]->enable(cgroup);
    *made = cgroup;
    return 0;
}

/* Linux cgroup_destroy_locked: no live child cgroups and no live processes. */
int cgroup_remove(cgroup_t *parent, const char *name) {
    cgroup_t *cgroup = cgroup_child_find(parent, name);
    if (!cgroup) return -ENOENT;
    if (cgroup->children_by_name.root || cgroup->process_count) return -EBUSY;
    cgroup->removed = 1;
    balanced_tree_remove(&parent->children_by_name, &cgroup->name_node.tree_node);
    id_table_remove(&parent->children_by_id, cgroup->child_id);
    for (cgroup_t *ancestor = parent; ancestor; ancestor = ancestor->parent) {
        ancestor->descendant_count--;
        ancestor->dying_descendant_count++;
    }
    cgroup_put(cgroup);
    return 0;
}

/* ── Membership and task charges ─────────────────────────────────────── */

static void populated_adjust(cgroup_t *cgroup, int delta) {
    for (; cgroup; cgroup = cgroup->parent) cgroup->populated_count = (uint32_t)((int)cgroup->populated_count + delta);
}

static void tasks_adjust(cgroup_t *cgroup, int64_t delta) {
    for (; cgroup; cgroup = cgroup->parent) {
        cgroup->task_count = (uint64_t)((int64_t)cgroup->task_count + delta);
        if (cgroup->task_count > cgroup->pids.peak) cgroup->pids.peak = cgroup->task_count;
    }
}

static void member_link(linux_process_t *process, cgroup_t *cgroup) {
    process->cgroup_previous = NULL;
    process->cgroup_next = cgroup->processes;
    if (cgroup->processes) cgroup->processes->cgroup_previous = process;
    cgroup->processes = process;
    process->cgroup_member = 1;
    cgroup->process_count++;
    populated_adjust(cgroup, 1);
}

static void member_unlink(linux_process_t *process) {
    cgroup_t *cgroup = process->cgroup;
    if (process->cgroup_previous) process->cgroup_previous->cgroup_next = process->cgroup_next;
    else cgroup->processes = process->cgroup_next;
    if (process->cgroup_next) process->cgroup_next->cgroup_previous = process->cgroup_previous;
    process->cgroup_previous = process->cgroup_next = NULL;
    process->cgroup_member = 0;
    cgroup->process_count--;
    populated_adjust(cgroup, -1);
}

/* Linux cgroup_migrate_vet_dst: a live cgroup, and no processes inside a cgroup that enables controllers below it. */
static int destination_vet(const cgroup_t *destination) {
    if (destination->removed) return -ENODEV;
    if (destination != &root_cgroup && destination->subtree_control) return -EBUSY;
    return 0;
}

/* Every thread of the process moves at once, with its pids charge and its CPU group. */
static void process_migrate(linux_process_t *process, cgroup_t *destination) {
    cgroup_t *source = process->cgroup;
    if (source == destination) return;
    cgroup_get(destination);
    member_unlink(process);
    tasks_adjust(source, -(int64_t)process->cgroup_tasks);
    process->cgroup = destination;
    member_link(process, destination);
    tasks_adjust(destination, process->cgroup_tasks);
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next)
        if (thread->state != THREAD_DEAD) sched_set_group(thread, &destination->cpu);
    cgroup_put(source);
}

void cgroup_process_create(linux_process_t *process, linux_process_t *parent) {
    cgroup_t *cgroup = parent ? parent->cgroup : &root_cgroup;
    cgroup_get(cgroup);
    process->cgroup = cgroup;
    member_link(process, cgroup);
}

int cgroup_process_clone_into(linux_process_t *process, int descriptor, int same_process) {
    cgroup_t *destination = cgroup_from_descriptor(descriptor);
    if (!destination) return -EBADF;
    if (same_process) return destination == process->cgroup ? 0 : -EOPNOTSUPP;   /* no threaded cgroups */
    int vetted = destination_vet(destination);
    if (vetted < 0) return vetted;
    process_migrate(process, destination);
    return 0;
}

void cgroup_process_exit(linux_process_t *process) {
    if (process->cgroup_member) member_unlink(process);
}

void cgroup_process_reap(linux_process_t *process) {
    if (!process->cgroup || !process->cgroup_tasks) return;
    tasks_adjust(process->cgroup, -(int64_t)process->cgroup_tasks);
    process->cgroup_tasks = 0;
}

void cgroup_process_release(linux_process_t *process) {
    if (!process->cgroup) return;
    if (process->cgroup_member) member_unlink(process);
    cgroup_put(process->cgroup);
    process->cgroup = NULL;
}

int cgroup_task_charge(linux_process_t *process) {
    for (cgroup_t *cgroup = process->cgroup; cgroup; cgroup = cgroup->parent)
        for (uint32_t index = 0; index < CGROUP_CONTROLLER_COUNT; index++) {
            if (!(cgroup->controllers & (1u << index)) || !cgroup_controllers[index]->can_fork) continue;
            int allowed = cgroup_controllers[index]->can_fork(cgroup);
            if (allowed < 0) return allowed;
        }
    tasks_adjust(process->cgroup, 1);
    process->cgroup_tasks++;
    return 0;
}

void cgroup_task_uncharge(linux_process_t *process) {
    tasks_adjust(process->cgroup, -1);
    process->cgroup_tasks--;
}

void cgroup_thread_attach(linux_process_t *process, thread_t *thread) {
    sched_set_group(thread, &process->cgroup->cpu);
}

/* ── cgroup.procs and cgroup.threads ─────────────────────────────────── */

static void procs_show(cgroup_t *cgroup, cgroup_text_t *text) {
    for (linux_process_t *process = cgroup->processes; process; process = process->cgroup_next) {
        cgroup_text_append_decimal(text, (uint64_t)linux_pid(process));
        cgroup_text_append(text, "\n");
    }
}

/* A pid names its thread group; a thread id is accepted too, as in Linux; 0 is the writer. */
static linux_process_t *process_named(uint64_t pid) {
    if (pid == 0) return linux_current_process();
    if (pid > INT32_MAX) return NULL;
    linux_process_t *process = linux_process_find((int32_t)pid);
    if (process) return process;
    linux_thread_t *thread = linux_thread_find((int32_t)pid);
    return thread ? thread->process : NULL;
}

static int procs_write(cgroup_t *cgroup, char *command) {
    uint64_t pid;
    if (cgroup_parse_decimal(command, &pid) < 0) return -EINVAL;
    linux_process_t *process = process_named(pid);
    if (!process) return -ESRCH;
    int vetted = destination_vet(cgroup);
    if (vetted < 0) return vetted;
    process_migrate(process, cgroup);
    return 0;
}

static void threads_show(cgroup_t *cgroup, cgroup_text_t *text) {
    for (linux_process_t *process = cgroup->processes; process; process = process->cgroup_next)
        for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
            if (thread->state == THREAD_DEAD) continue;
            cgroup_text_append_decimal(text, thread->tid);
            cgroup_text_append(text, "\n");
        }
}

/* Domain cgroups only: a thread may not leave its process's cgroup (Linux EOPNOTSUPP without threaded mode). */
static int threads_write(cgroup_t *cgroup, char *command) {
    uint64_t tid;
    if (cgroup_parse_decimal(command, &tid) < 0) return -EINVAL;
    linux_thread_t *thread = tid ? (tid <= INT32_MAX ? linux_thread_find((int32_t)tid) : NULL) : linux_current_thread();
    if (!thread) return -ESRCH;
    return thread->process->cgroup == cgroup ? 0 : -EOPNOTSUPP;
}

/* ── cgroup.controllers and cgroup.subtree_control ───────────────────── */

static void controller_names_show(uint32_t mask, cgroup_text_t *text) {
    int first = 1;
    for (uint32_t index = 0; index < CGROUP_CONTROLLER_COUNT; index++) {
        if (!(mask & (1u << index))) continue;
        if (!first) cgroup_text_append(text, " ");
        cgroup_text_append(text, cgroup_controllers[index]->name);
        first = 0;
    }
    cgroup_text_append(text, "\n");
}

static void controllers_show(cgroup_t *cgroup, cgroup_text_t *text) { controller_names_show(cgroup->controllers, text); }

static void subtree_control_show(cgroup_t *cgroup, cgroup_text_t *text) { controller_names_show(cgroup->subtree_control, text); }

static int controller_index(const char *name) {
    for (uint32_t index = 0; index < CGROUP_CONTROLLER_COUNT; index++)
        if (cgroup_name_compare(cgroup_controllers[index]->name, name) == 0) return (int)index;
    return -1;
}

/* Linux cgroup_subtree_control_write: "+name" enables, "-name" disables, the last token for a name wins. */
static int subtree_tokens_parse(char *command, uint32_t *enable, uint32_t *disable) {
    for (char *token = cgroup_word_take(&command); *token; token = cgroup_word_take(&command)) {
        int index = controller_index(token + 1);
        if (index < 0 || (token[0] != '+' && token[0] != '-')) return -EINVAL;
        uint32_t bit = 1u << index;
        if (token[0] == '+') { *enable |= bit; *disable &= ~bit; }
        else                 { *disable |= bit; *enable &= ~bit; }
    }
    return 0;
}

static void children_apply(cgroup_t *cgroup, uint32_t index, int enable) {
    const cgroup_controller_t *controller = cgroup_controllers[index];
    uint32_t id = 0;
    for (cgroup_t *child = id_table_next(&cgroup->children_by_id, &id); child; id++, child = id_table_next(&cgroup->children_by_id, &id)) {
        if (enable) {
            child->controllers |= 1u << index;
            if (controller->enable) controller->enable(child);
        } else {
            if (controller->disable) controller->disable(child);
            child->controllers &= ~(1u << index);
        }
        cgroup_files_changed(child, controller);
    }
}

static int subtree_control_write(cgroup_t *cgroup, char *command) {
    uint32_t enable = 0, disable = 0;
    int parsed = subtree_tokens_parse(command, &enable, &disable);
    if (parsed < 0) return parsed;
    enable &= ~cgroup->subtree_control;
    disable &= cgroup->subtree_control;
    if (!enable && !disable) return 0;
    if (enable & ~cgroup->controllers) return -ENOENT;
    if (enable && cgroup != &root_cgroup && cgroup->process_count) return -EBUSY;   /* no internal processes */
    uint32_t id = 0;
    for (cgroup_t *child = id_table_next(&cgroup->children_by_id, &id); child; id++, child = id_table_next(&cgroup->children_by_id, &id))
        if (child->subtree_control & disable) return -EBUSY;
    cgroup->subtree_control = (cgroup->subtree_control | enable) & ~disable;
    for (uint32_t index = 0; index < CGROUP_CONTROLLER_COUNT; index++) {
        if (enable & (1u << index)) children_apply(cgroup, index, 1);
        if (disable & (1u << index)) children_apply(cgroup, index, 0);
    }
    return 0;
}

/* ── The other cgroup.* files ────────────────────────────────────────── */

static void events_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append(text, cgroup->populated_count ? "populated 1\n" : "populated 0\n");
    cgroup_text_append(text, "frozen 0\n");
}

static void type_show(cgroup_t *cgroup, cgroup_text_t *text) {
    (void)cgroup;
    cgroup_text_append(text, "domain\n");
}

static int type_write(cgroup_t *cgroup, char *command) {
    (void)cgroup;
    return cgroup_name_compare(command, "threaded") == 0 ? -EOPNOTSUPP : -EINVAL;
}

static void maximum_descendants_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append_limit(text, cgroup->maximum_descendants);
    cgroup_text_append(text, "\n");
}

static int maximum_descendants_write(cgroup_t *cgroup, char *command) {
    return cgroup_parse_limit(command, &cgroup->maximum_descendants);
}

static void maximum_depth_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append_limit(text, cgroup->maximum_depth);
    cgroup_text_append(text, "\n");
}

static int maximum_depth_write(cgroup_t *cgroup, char *command) {
    return cgroup_parse_limit(command, &cgroup->maximum_depth);
}

static void stat_show(cgroup_t *cgroup, cgroup_text_t *text) {
    cgroup_text_append(text, "nr_descendants ");
    cgroup_text_append_decimal(text, cgroup->descendant_count);
    cgroup_text_append(text, "\nnr_dying_descendants ");
    cgroup_text_append_decimal(text, cgroup->dying_descendant_count);
    cgroup_text_append(text, "\n");
}

/* Linux cgroup_kill_write: "1" sends SIGKILL to every process in the subtree, anything else is ERANGE. */
static int kill_write(cgroup_t *cgroup, char *command) {
    uint64_t value;
    if (cgroup_parse_decimal(command, &value) < 0) return -EINVAL;
    if (value != 1) return -ERANGE;
    signal_information_t information = { .code = SI_KERNEL };
    for (cgroup_t *member = cgroup; member; member = cgroup_descendant_next(member, cgroup))
        for (linux_process_t *process = member->processes; process; process = process->cgroup_next)
            signal_send_process(process, SIGKILL, &information);
    return 0;
}

/* Linux cgroup_base_files order, then the pressure files (cgroup_psi_files). */
const cgroup_file_t cgroup_core_files[] = {
    { "cgroup.type",             CGROUP_FILE_NOT_ON_ROOT, type_show,                type_write },
    { "cgroup.procs",            0,                       procs_show,               procs_write },
    { "cgroup.threads",          0,                       threads_show,             threads_write },
    { "cgroup.controllers",      0,                       controllers_show,         NULL },
    { "cgroup.subtree_control",  0,                       subtree_control_show,     subtree_control_write },
    { "cgroup.events",           CGROUP_FILE_NOT_ON_ROOT, events_show,              NULL },
    { "cgroup.max.descendants",  0,                       maximum_descendants_show, maximum_descendants_write },
    { "cgroup.max.depth",        0,                       maximum_depth_show,       maximum_depth_write },
    { "cgroup.stat",             0,                       stat_show,                NULL },
    { "cgroup.kill",             CGROUP_FILE_NOT_ON_ROOT, NULL,                     kill_write },
    { "cpu.stat",                0,                       cgroup_cpu_stat_show,     NULL },
    { "io.pressure",             0,                       cgroup_io_pressure_show,  NULL },
    { "memory.pressure",         0,                       cgroup_memory_pressure_show, NULL },
    { "cpu.pressure",            0,                       cgroup_cpu_pressure_show, NULL },
};
const uint32_t cgroup_core_file_count = sizeof(cgroup_core_files) / sizeof(cgroup_core_files[0]);

void cgroup_initialize(void) {
    sched_group_initialize(&root_cgroup.cpu, NULL);
    hierarchy_initialize(&root_cgroup, NULL);
    cgroup_filesystem_initialize(&root_cgroup);
}
