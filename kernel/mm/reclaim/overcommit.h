/* kernel/mm/reclaim/overcommit.h — commit accounting and vm.overcommit_memory (see docs/kernel/memory.md, "Overcommit"). */
#pragma once
#include <stdint.h>

typedef enum { OVERCOMMIT_GUESS, OVERCOMMIT_ALWAYS, OVERCOMMIT_NEVER } overcommit_mode_t;

extern int64_t overcommit_memory;   /* vm.overcommit_memory: overcommit_mode_t */
extern int64_t overcommit_ratio;    /* vm.overcommit_ratio: percent of RAM in CommitLimit */

/* Linux __vm_enough_memory: may pages more private writable memory be promised? */
int      commit_allowed(uint64_t pages);
/* Adds (or with a negative count removes) committed pages: Committed_AS. */
void     commit_add(int64_t pages);
uint64_t commit_committed_pages(void);
/* CommitLimit: swap + RAM * overcommit_ratio / 100. */
uint64_t commit_limit_pages(void);
