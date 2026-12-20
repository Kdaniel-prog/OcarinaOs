/* kernel/compatibility/linux/process/proc/process_filesystem.h — /proc/<pid>: one directory per process, files generated on read (see docs/kernel/linux-abi.md, "proc"). */
#pragma once
#include "compatibility/linux/process/task.h"
#include "lib/text/text.h"
#include "vfs/vfs.h"

/* The process a /proc node describes, held by a reference; the thread is set only under the process lock and is NULL
   once every thread of a zombie is freed. */
typedef struct process_view {
    linux_process_t *process;
    linux_thread_t  *thread;
} process_view_t;

/* Replaces the lookup and readdir of /proc, which lists the live processes besides its fixed entries. */
void process_filesystem_initialize(vnode_t *proc_directory);

/* Linux __ptrace_may_access for PTRACE_MODE_READ: the same process, the same IDs, or CAP_SYS_PTRACE. */
int  process_may_access(linux_process_t *target);

/* The generated files of one process (process_information.c); the shown ones and the writes run under the process lock. */
void    process_information_stat(const process_view_t *view, text_t *text);
void    process_information_statm(const process_view_t *view, text_t *text);
void    process_information_status(const process_view_t *view, text_t *text);
void    process_information_limits(const process_view_t *view, text_t *text);
void    process_information_oom_score(const process_view_t *view, text_t *text);
void    process_information_oom_score_adjust(const process_view_t *view, text_t *text);
void    process_information_comm(const process_view_t *view, text_t *text);
int64_t process_information_oom_score_adjust_write(const process_view_t *view, const void *buffer, uint64_t length);
int64_t process_information_comm_write(const process_view_t *view, const void *buffer, uint64_t length);
int64_t process_information_cmdline(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length);
int64_t process_information_environ(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length);
int64_t process_information_maps(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length);
