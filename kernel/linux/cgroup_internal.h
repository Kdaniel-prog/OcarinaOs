/* kernel/linux/cgroup_internal.h — cgroup v2 internals shared by the core, its filesystem and the controllers; see docs/linux-abi.md ("cgroup v2"). */
#pragma once
#include "cgroup.h"
#include "task.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/balanced_tree.h"
#include "../../kernel/lib/id_table.h"

#define CGROUP_LIMIT_MAXIMUM   UINT64_MAX   /* written and shown as "max" */
#define CGROUP_FILE_NOT_ON_ROOT 0x1

typedef enum { CGROUP_CONTROLLER_CPU, CGROUP_CONTROLLER_PIDS, CGROUP_CONTROLLER_COUNT } cgroup_controller_index_t;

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

/* A controller (Linux cgroup_subsys): its files appear in a cgroup once the parent's cgroup.subtree_control enables it. */
typedef struct cgroup_controller {
    const char          *name;
    const cgroup_file_t *files;
    uint32_t             file_count;
    void               (*enable)(cgroup_t *cgroup);    /* switched on for cgroup: start from the defaults */
    void               (*disable)(cgroup_t *cgroup);   /* switched off: cgroup stops limiting */
    int                (*can_fork)(cgroup_t *cgroup);  /* a new task below cgroup; a negative errno refuses it */
} cgroup_controller_t;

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
};

/* Core (cgroup.c) */
extern const cgroup_controller_t *const cgroup_controllers[CGROUP_CONTROLLER_COUNT];
extern const cgroup_file_t cgroup_core_files[];
extern const uint32_t      cgroup_core_file_count;
cgroup_t *cgroup_root(void);
void      cgroup_get(cgroup_t *cgroup);
void      cgroup_put(cgroup_t *cgroup);
cgroup_t *cgroup_child_find(cgroup_t *parent, const char *name);
/* Pre-order walk of subtree: start with position = subtree; NULL after the last descendant. */
cgroup_t *cgroup_descendant_next(cgroup_t *position, const cgroup_t *subtree);
int       cgroup_make(cgroup_t *parent, const char *name, cgroup_t **made);
int       cgroup_remove(cgroup_t *parent, const char *name);
/* Directory vnode freed: the cgroup goes too once nothing references it. */
void      cgroup_directory_released(cgroup_t *cgroup);

/* Filesystem (cgroup_filesystem.c) */
void      cgroup_filesystem_initialize(cgroup_t *root);
void      cgroup_directory_initialize(cgroup_t *cgroup);
cgroup_t *cgroup_from_descriptor(int descriptor);
/* A controller's files appeared in or vanished from cgroup: drop cached names. */
void      cgroup_files_changed(cgroup_t *cgroup, const cgroup_controller_t *controller);
/* The interface file name, in any cgroup, with any controller: a child cgroup may not take the name. */
int       cgroup_file_name_reserved(const char *name);
void      cgroup_text_append(cgroup_text_t *text, const char *string);
void      cgroup_text_append_decimal(cgroup_text_t *text, uint64_t value);
void      cgroup_text_append_limit(cgroup_text_t *text, uint64_t value);
void      cgroup_text_append_path(cgroup_text_t *text, const cgroup_t *cgroup);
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
void      cgroup_cpu_stat_show(cgroup_t *cgroup, cgroup_text_t *text);
void      cgroup_io_pressure_show(cgroup_t *cgroup, cgroup_text_t *text);
void      cgroup_memory_pressure_show(cgroup_t *cgroup, cgroup_text_t *text);
void      cgroup_cpu_pressure_show(cgroup_t *cgroup, cgroup_text_t *text);
