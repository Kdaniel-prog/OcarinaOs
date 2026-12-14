/* kernel/linux/cgroup.h — cgroup v2 hooks for process creation and teardown; see docs/linux-abi.md ("cgroup v2"). */
#pragma once
#include <stdint.h>

struct linux_process;
struct thread;

/* Builds the root cgroup and mounts it at /sys/fs/cgroup. */
void cgroup_initialize(void);

/* The text of /proc/<pid>/cgroup read at offset: the unified hierarchy line "0::/path". */
int64_t cgroup_process_read(struct linux_process *process, void *buffer, uint64_t offset, uint64_t length);

/* A new process joins its parent's cgroup (the root for boot processes). */
void cgroup_process_create(struct linux_process *process, struct linux_process *parent);
/* clone3 CLONE_INTO_CGROUP: moves the new, threadless process into the cgroup directory open as descriptor. */
int  cgroup_process_clone_into(struct linux_process *process, int descriptor, int same_process);
/* The process became a zombie: it leaves cgroup.procs and may make its cgroup unpopulated. */
void cgroup_process_exit(struct linux_process *process);
/* The zombie is reaped (or a failed fork drops it): its last thread stops counting against pids.max. */
void cgroup_process_reap(struct linux_process *process);
/* The linux_process_t is freed: drops its cgroup reference. */
void cgroup_process_release(struct linux_process *process);

/* Charges one more thread of process to its cgroup; -EAGAIN when a pids.max on the way is reached. */
int  cgroup_task_charge(struct linux_process *process);
void cgroup_task_uncharge(struct linux_process *process);
/* A new thread of process starts in the CPU group of the process's cgroup. */
void cgroup_thread_attach(struct linux_process *process, struct thread *thread);
