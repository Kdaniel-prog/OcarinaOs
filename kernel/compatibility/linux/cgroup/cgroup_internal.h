/* kernel/compatibility/linux/cgroup/cgroup_internal.h — cgroup v2 internals shared by the core, its filesystem and the controllers; see docs/kernel/linux-abi.md ("cgroup v2"). */
#pragma once
#include "cgroup.h"
#include "compatibility/linux/process/task.h"
#include "sched/sched.h"
#include "lib/data_structures/balanced_tree.h"
#include "lib/data_structures/id_table.h"

#define CGROUP_LIMIT_MAXIMUM   UINT64_MAX   /* written and shown as "max" */
#define CGROUP_FILE_NOT_ON_ROOT 0x1
#define CGROUP_FILE_NOTIFIES    0x2   /* open files poll POLLPRI when the content changed since they read it (kernfs notify) */
#define CGROUP_FILE_SLOT_SHIFT  8     /* the cgroup_notify_slot_t of a notifying file, in the bits above the flags */
#define CGROUP_FILE_NOTIFY(slot) (CGROUP_FILE_NOTIFIES | ((slot) << CGROUP_FILE_SLOT_SHIFT))
#define CGROUP_FILE_DELEGATED   0x4   /* owned by the cgroup directory's owner, so a delegatee may write it */
#define CGROUP_FILE_LOCKS_ITSELF 0x8  /* write runs without the cgroup lock: it takes locks ranked before it (migration, reclaim) */

typedef enum { CGROUP_CONTROLLER_CPUSET, CGROUP_CONTROLLER_CPU, CGROUP_CONTROLLER_IO, CGROUP_CONTROLLER_MEMORY, CGROUP_CONTROLLER_PIDS, CGROUP_CONTROLLER_COUNT } cgroup_controller_index_t;

/* Files that report changes to pollers and inotify. */
typedef enum { CGROUP_NOTIFY_EVENTS, CGROUP_NOTIFY_MEMORY_EVENTS, CGROUP_NOTIFY_COUNT } cgroup_notify_slot_t;

typedef struct cgroup cgroup_t;

/* Children are found by name in an AVL tree; a stack key needs only these two fields. */
typedef struct cgroup_name_node {
    balanced_tree_node_t tree_node;
    char                *name;
} cgroup_name_node_t;

/* Text of a read, grown on demand; failed is set when memory ran out. */
typedef struct cgroup_text {
    char    *data;
    uint64_t length, capacity;
    int      failed;
} cgroup_text_t;

/* One interface file; show == NULL is write-only, write == NULL read-only. write gets the command with whitespace stripped. */
typedef struct cgroup_file {
    const char *name;
    uint32_t    flags;   /* CGROUP_FILE_* */
    void      (*show)(cgroup_t *cgroup, cgroup_text_t *text);
    int       (*write)(cgroup_t *cgroup, char *command);
} cgroup_file_t;

static inline cgroup_notify_slot_t cgroup_file_slot(const cgroup_file_t *file) { return (cgroup_notify_slot_t)(file->flags >> CGROUP_FILE_SLOT_SHIFT); }

/* A controller (Linux cgroup_subsys): its files appear in a cgroup once the parent's cgroup.subtree_control enables it. */
typedef struct cgroup_controller {
    const char          *name;
    const cgroup_file_t *files;
    uint32_t             file_count;
    void               (*enable)(cgroup_t *cgroup);    /* switched on for cgroup: start from the defaults */
    void               (*disable)(cgroup_t *cgroup);   /* switched off: cgroup stops limiting */
    int                (*can_fork)(cgroup_t *cgroup);  /* a new task below cgroup; a negative errno refuses it */
} cgroup_controller_t;

/* io controller: one entry per block device that has a setting or has seen I/O, sorted by device number. */
typedef struct cgroup_io_entry {
    uint32_t device;                       /* vfs_device_encode(major, minor) */
    uint32_t weight;                       /* 0 = the cgroup default */
    uint64_t maximum[4];                   /* io.max: read and write bytes per second, read and write operations per second */
    uint64_t next_free[4];                 /* io.max: monotonic nanoseconds when the next request fits each limit */
    uint64_t bytes_read, bytes_written, operations_read, operations_written;
    uint32_t active_weight;                /* io.weight: the weight counted in the parent's child_active_weight_sum while active */
    uint32_t active_references;            /* io.weight: own queued or running requests plus active children; 0 = inactive */
    uint64_t child_active_weight_sum;      /* io.weight: the weights of the active children, the divisor of their shares */
    uint64_t virtual_finish;               /* io.weight: fair-queueing finish tag of this cgroup's latest request */
} cgroup_io_entry_t;

typedef struct cgroup_io {
    uint32_t           default_weight;     /* io.weight "default" */
    uint32_t           entry_count, entry_capacity;
    cgroup_io_entry_t *entries;
} cgroup_io_t;

/* memory.events lines. */
typedef enum { MEMORY_EVENT_LOW, MEMORY_EVENT_HIGH, MEMORY_EVENT_MAXIMUM, MEMORY_EVENT_OOM, MEMORY_EVENT_OOM_KILL, MEMORY_EVENT_COUNT } cgroup_memory_event_t;

/* memory controller, in pages. Counters are atomic and include the descendants; they run for every cgroup but the root, limits only while the controller is enabled. */
typedef struct cgroup_memory {
    uint32_t  owner;                         /* the id recorded in the frames charged to this cgroup (kernel/mm/physical/page_owner.h) */
    uint64_t  usage, peak, anonymous, file;  /* memory.current, memory.peak, memory.stat anon and file */
    uint64_t  swap_usage;                    /* memory.swap.current */
    uint64_t  own_charges;                   /* pages and swap slots charged to this cgroup itself: a removed cgroup stays until they are gone */
    uint64_t  maximum, high, low, minimum, swap_maximum;   /* memory.max, .high, .low, .min, .swap.max; CGROUP_LIMIT_MAXIMUM = max */
    uint64_t  protected_low, protected_minimum;            /* min(usage, setting) as counted in the parent's children sums */
    uint64_t  children_low, children_minimum;              /* sums over the children, the divisor when the parent affords less */
    uint64_t  events[MEMORY_EVENT_COUNT];
    uint64_t  swap_events_maximum, swap_events_failed;     /* memory.swap.events */
    uint64_t  reclaim_credit;                /* memory.min and memory.low: pages above the protection that reclaim may take, in proportion */
    uint32_t  high_charges;                  /* charges above memory.high since the last reclaim and throttle */
    int       oom_group;                     /* memory.oom.group */
    int       dying;                         /* rmdir done while pages were still charged */
    cgroup_t *dying_next;
} cgroup_memory_t;

/* cpuset.cpus.partition: member shares its parent's CPUs; root and isolated own theirs, taken from the parent. */
typedef enum { CPUSET_MEMBER, CPUSET_ROOT, CPUSET_ISOLATED } cgroup_cpuset_partition_t;

/* cpuset controller: bit n of each mask = CPU n. */
typedef struct cgroup_cpuset {
    uint64_t    requested_cpus;       /* cpuset.cpus; 0 = whatever the parent has */
    uint64_t    available_cpus;       /* what the parent hands this cgroup: its requested CPUs among the parent's, or all of the parent's */
    uint64_t    effective_cpus;       /* cpuset.cpus.effective: available minus what child partitions took; the CPUs its threads run on */
    uint32_t    partition;            /* cpuset.cpus.partition as written */
    int         partition_valid;      /* the partition holds its CPUs */
    const char *invalid_reason;       /* why a requested partition does not hold */
    int         memory_node_set;      /* cpuset.mems names node 0 (the only node) */
} cgroup_cpuset_t;

typedef struct cgroup_pids {
    uint64_t maximum;          /* pids.max */
    uint64_t peak;             /* pids.peak */
    uint64_t events_maximum;   /* pids.events "max": forks refused by this limit */
} cgroup_pids_t;

struct cgroup {
    vnode_t              directory;          /* the cgroup's directory in the cgroup2 filesystem */
    cgroup_t            *parent;             /* referenced */
    cgroup_name_node_t   name_node;          /* the name, in the parent's children_by_name */
    uint32_t             child_id;           /* slot in the parent's children_by_id, the readdir order */
    balanced_tree_t      children_by_name;
    id_table_t           children_by_id;
    linux_process_t     *processes;          /* live member processes, linked through cgroup_next */
    uint32_t             process_count;
    uint32_t             populated_count;    /* live processes here and below: cgroup.events "populated" */
    uint64_t             task_count;         /* charged threads here and below: pids.current */
    uint32_t             depth;
    uint32_t             descendant_count, dying_descendant_count;
    uint64_t             maximum_depth, maximum_descendants;
    uint32_t             controllers;        /* bit per controller: enabled here (the parent's subtree_control) */
    uint32_t             subtree_control;    /* enabled for the children */
    int                  reference_count;    /* the parent's link, children, processes, open interface files */
    int                  removed;            /* rmdir done; freed with the last reference */
    sched_group_t        cpu;                /* cpu.stat always; cpu.weight and cpu.max with the cpu controller */
    cgroup_pids_t        pids;
    cgroup_io_t          io;
    cgroup_cpuset_t      cpuset;
    cgroup_memory_t      memory;
    linux_wait_queue_t   event_waiters;      /* pollers of the notifying files */
    uint64_t             notify_generation[CGROUP_NOTIFY_COUNT];   /* counts the changes of each notifying file */
    vnode_t             *notify_vnode[CGROUP_NOTIFY_COUNT];        /* its live vnode, so inotify watches stay on one object; not referenced */
    linux_wait_queue_t   freeze_waiters;     /* threads parked by cgroup.freeze */
    uint32_t             freezing;           /* cgroup.freeze set here or in an ancestor: threads park at their next return to user mode */
    int                  freeze_requested;   /* cgroup.freeze of this cgroup itself */
    int                  frozen;             /* cgroup.events "frozen": freezing and every live thread below is parked */
    uint32_t             parked_count;       /* threads parked here and below */
    uint64_t             zombie_task_count;  /* charged threads of zombies here and below: they never park */
};

/* Core (cgroup.c) */
extern const cgroup_controller_t *const cgroup_controllers[CGROUP_CONTROLLER_COUNT];
extern const cgroup_file_t cgroup_core_files[];
extern const uint32_t      cgroup_core_file_count;
cgroup_t *cgroup_root(void);
/* The cgroup lock (docs/kernel/scheduler.md, "Cgroup lock"): the hierarchy, membership, counts, references and freezer. */
void      cgroup_lock_acquire(void);
void      cgroup_lock_release(void);
void      cgroup_get(cgroup_t *cgroup);
void      cgroup_put(cgroup_t *cgroup);
cgroup_t *cgroup_child_find(cgroup_t *parent, const char *name);
/* Pre-order walk of subtree: start with position = subtree; NULL after the last descendant. */
cgroup_t *cgroup_descendant_next(cgroup_t *position, const cgroup_t *subtree);
int       cgroup_make(cgroup_t *parent, const char *name, cgroup_t **made);
int       cgroup_remove(cgroup_t *parent, const char *name);
int       cgroup_rename(cgroup_t *cgroup, const char *name);
const cgroup_t *cgroup_common_ancestor(const cgroup_t *first, const cgroup_t *second);
/* Delegation: whether the caller may move process into destination (Linux cgroup_procs_write_permission). */
int       cgroup_migration_permitted(const linux_process_t *process, const cgroup_t *destination);
/* The content of a notifying file changed: wakes its pollers and raises IN_MODIFY on its vnode. */
void      cgroup_notify(cgroup_t *cgroup, cgroup_notify_slot_t slot);
/* Directory vnode freed, under the cgroup lock: the cgroup goes too once nothing references it. */
void      cgroup_directory_released(cgroup_t *cgroup);

/* Filesystem (cgroup_filesystem.c) */
void      cgroup_filesystem_initialize(cgroup_t *root);
void      cgroup_directory_initialize(cgroup_t *cgroup);
/* The cgroup of a cgroup directory descriptor with a reference (cgroup_put), or NULL. */
cgroup_t *cgroup_from_descriptor(int descriptor);
/* A controller's files appeared in or vanished from cgroup: drop cached names. */
void      cgroup_files_changed(cgroup_t *cgroup, const cgroup_controller_t *controller);
/* The interface file name, in any cgroup, with any controller: a child cgroup may not take the name. */
int       cgroup_file_name_reserved(const char *name);
void      cgroup_text_append(cgroup_text_t *text, const char *string);
void      cgroup_text_append_decimal(cgroup_text_t *text, uint64_t value);
void      cgroup_text_append_limit(cgroup_text_t *text, uint64_t value);
/* The path of cgroup from the root of the reader's cgroup namespace (base; NULL = the real root), with "/.." for cgroups outside it. */
void      cgroup_text_append_path(cgroup_text_t *text, const cgroup_t *cgroup, const cgroup_t *base);
/* strcmp order of two names. */
int       cgroup_name_compare(const char *left, const char *right);
/* Splits the next whitespace-separated word off *command, NUL-terminating it in place; "" at the end. */
char     *cgroup_word_take(char **command);
/* Whole-string decimal (0 or -EINVAL); "max" also accepted by cgroup_parse_limit. */
int       cgroup_parse_decimal(const char *string, uint64_t *value);
int       cgroup_parse_limit(const char *string, uint64_t *value);

/* Controllers (cgroup_controllers.c) */
extern const cgroup_controller_t cgroup_cpu_controller;
extern const cgroup_controller_t cgroup_pids_controller;
extern const cgroup_controller_t cgroup_io_controller;
extern const cgroup_controller_t cgroup_cpuset_controller;
extern const cgroup_controller_t cgroup_memory_controller;
/* Frees the io settings and counters of cgroup (it is being freed). */
void      cgroup_io_release(cgroup_t *cgroup);
/* cpuset controller (cgroup_cpuset.c): a new cgroup starts with its parent's CPUs. */
void      cgroup_cpuset_inherit(cgroup_t *cgroup);
/* The root cgroup's CPUs are every CPU. */
void      cgroup_cpuset_initialize(cgroup_t *root);
/* The threads of process run on the CPUs of its cgroup. */
void      cgroup_cpuset_apply_process(const linux_process_t *process);
/* Memory controller (cgroup_memory.c): the owner id of a new cgroup; -ENOMEM when the table is full. */
int       cgroup_memory_attach(cgroup_t *cgroup);
/* The cgroup is freed: gives its owner id back. */
void      cgroup_memory_release(cgroup_t *cgroup);
/* rmdir: while pages or swap slots are still charged to cgroup it stays, dying, until they are gone. */
void      cgroup_memory_removed(cgroup_t *cgroup);
/* Registers the page and swap charging hooks. */
void      cgroup_memory_initialize(void);
/* Starts counting block I/O per cgroup. */
void      cgroup_io_initialize(void);
void      cgroup_cpu_stat_show(cgroup_t *cgroup, cgroup_text_t *text);
void      cgroup_io_pressure_show(cgroup_t *cgroup, cgroup_text_t *text);
void      cgroup_memory_pressure_show(cgroup_t *cgroup, cgroup_text_t *text);
void      cgroup_cpu_pressure_show(cgroup_t *cgroup, cgroup_text_t *text);
