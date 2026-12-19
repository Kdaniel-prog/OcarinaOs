/* kernel/compatibility/linux/cgroup/cgroup.h — cgroup v2 hooks for process creation and teardown; see docs/kernel/linux-abi.md ("cgroup v2"). */
#pragma once
#include <stdint.h>

struct linux_process;
struct linux_thread;
struct cgroup;
struct thread;

/* The cgroup lock (docs/kernel/scheduler.md, "Cgroup lock"): the hierarchy, membership, counts, references, freezer
   and process->cgroup. Recursive; ranks after the address-space, VFS and volume locks and before the process lock. */
void cgroup_lock_acquire(void);
void cgroup_lock_release(void);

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
/* Park all other Linux tasks or roll back on timeout. A successful caller must thaw. */
int cgroup_power_freeze(uint64_t deadline_tick);
void cgroup_power_thaw(void);

/* A thread of a process in a frozen cgroup parks here on every return to user mode until the cgroup thaws or the process dies. */
void cgroup_freeze_park(struct linux_thread *thread);
/* The thread's cgroup is frozen: its blocking calls end early, so it reaches cgroup_freeze_park. */
int  cgroup_freeze_pending(const struct linux_thread *thread);
/* unshare(CLONE_NEWCGROUP): the process's cgroup becomes the root of its cgroup namespace. */
int  cgroup_namespace_unshare(struct linux_process *process);
/* The root of the process's cgroup namespace; NULL for the real root. */
struct cgroup *cgroup_namespace_root(const struct linux_process *process);
/* The linux_process_t is freed: drops its cgroup reference. */
void cgroup_process_release(struct linux_process *process);

/* Whether process is in group or one of its descendants. */
int  cgroup_process_within(const struct linux_process *process, const struct cgroup *group);
/* A dying memory cgroup whose last charge went away is freed (kernel services thread). */
void cgroup_memory_dying_release(void);
/* The OOM killer killed process: oom_kill of its cgroup and the ancestors. */
void cgroup_memory_oom_kill_event(const struct linux_process *process);
/* The cgroup of the OOM kill group (memory.oom.group) that victim's death takes the whole subtree of, NULL for just the victim; domain bounds the search. */
struct cgroup *cgroup_memory_oom_group(const struct linux_process *victim, const struct cgroup *domain);

/* Charges one more thread of process to its cgroup; -EAGAIN when a pids.max on the way is reached. */
int  cgroup_task_charge(struct linux_process *process);
void cgroup_task_uncharge(struct linux_process *process);
/* A new thread of process starts in the CPU group of the process's cgroup. */
void cgroup_thread_attach(struct linux_process *process, struct thread *thread);
