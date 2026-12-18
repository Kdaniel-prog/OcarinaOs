/* kernel/compatibility/linux/memory/reclaim/out_of_memory.h — the OOM killer and oom_score (see docs/kernel/memory.md, "Out of memory"). */
#pragma once
#include <stdint.h>

struct linux_process;
struct cgroup;

#define OOM_SCORE_ADJUST_MINIMUM (-1000)   /* never chosen */
#define OOM_SCORE_ADJUST_MAXIMUM 1000      /* chosen first */

/* Registers the killer with reclaim: it runs when an allocation still fails after direct reclaim. */
void    linux_out_of_memory_initialize(void);
/* A memory cgroup is at memory.max and reclaim freed nothing: kills a process inside it (memory.oom.group: the whole group) and waits for its memory; 0 when nothing can be killed. */
int     linux_out_of_memory_group(struct cgroup *group);
/* The task code calls this when a process's address space is gone, so a waiting allocation retries. */
void    linux_out_of_memory_address_space_released(struct linux_process *process);
/* Victims chosen since boot: oom_kill of /proc/vmstat. */
uint64_t linux_out_of_memory_kill_count(void);
/* /proc/<pid>/oom_score: 0..2000, 0 for processes that are never chosen. */
int64_t linux_out_of_memory_score(struct linux_process *process);
