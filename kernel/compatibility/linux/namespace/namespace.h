#pragma once
#include <stdint.h>
#include "compatibility/linux/linux_uapi.h"
/* Namespaces of a Linux process: kinds, nsfs files, setns and unshare; see docs/kernel/linux-abi.md ("Namespaces"). */

struct linux_process;
struct open_file;
struct dentry;

/* A new kind is a value here, a clone flag in linux_uapi.h and a row in the kind table of namespace.c. */
typedef enum { NAMESPACE_UTS, NAMESPACE_IPC, NAMESPACE_KIND_COUNT } namespace_kind_t;

#define NAMESPACE_CLONE_FLAGS (CLONE_NEWUTS | CLONE_NEWIPC)

struct namespace_operations;

typedef struct namespace {
    const struct namespace_operations *operations;
    uint64_t                           inode;             /* what /proc/<pid>/ns/<name> and fstat of its file report */
    int                                reference_count;   /* processes, nsfs files and links being followed */
} namespace_t;

typedef struct namespace_operations {
    const char      *name;            /* the /proc/<pid>/ns entry */
    namespace_kind_t kind;
    uint64_t         clone_flag;      /* the unshare and clone flag, and the nstype of setns */
    uint64_t         initial_inode;   /* Linux numbers of the boot namespaces (PROC_*_INIT_INO) */
    /* A new namespace that starts as a copy of the one of process (the initial one when process is NULL). */
    namespace_t *(*create)(const struct linux_process *process);
    void         (*destroy)(namespace_t *namespace);   /* the last reference is gone */
} namespace_operations_t;

extern const namespace_operations_t uts_namespace_operations, ipc_namespace_operations;

/* Memory for a namespace of size bytes (its namespace_t first), with a fresh inode number and one reference. */
namespace_t *namespace_allocate(uint64_t size, const namespace_operations_t *operations);
namespace_t *namespace_retain(namespace_t *namespace);
void         namespace_release(namespace_t *namespace);

/* The process starts in the boot namespaces (init), shares the caller's (fork), or gives its namespaces up (exit). */
void namespace_process_initial(struct linux_process *process);
void namespace_process_forked(struct linux_process *child, const struct linux_process *parent);
void namespace_process_exited(struct linux_process *process);
/* New namespaces for every kind in flags, installed in the process; nothing changes when one cannot be made. */
int  namespace_unshare(struct linux_process *process, uint64_t flags);

/* /proc/<pid>/ns/<name>: the link text "uts:[4026531838]", and the nsfs file it opens; kind is a namespace_kind_t. */
int64_t     namespace_link(const struct linux_process *process, int kind, char *buffer, uint64_t size);
int         namespace_follow(const struct linux_process *process, int kind, struct dentry **out);
const char *namespace_kind_name(int kind);
/* The kind named name, or -1. */
int         namespace_kind_find(const char *name);
/* /proc/<pid>/fd/N of an nsfs file shows "uts:[4026531838]"; -ENOENT for any other file. */
int64_t     namespace_file_link(const struct open_file *file, char *buffer, uint64_t size);
