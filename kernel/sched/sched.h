#pragma once
#include "process.h"

void sched_init(void);
void sched_add_thread(thread_t *t);
void sched_tick(void);          // called from PIT IRQ handler
void sched_yield(void);         // voluntary switch
thread_t *sched_current(void);  // currently running thread
thread_t *sched_run_queue_head(void); // head of circular run queue (for ps)

// Assembly context switch (context_switch.asm)
extern void context_switch(thread_ctx_t *old_ctx,
                            thread_ctx_t *new_ctx,
                            uint64_t      new_cr3);
