#pragma once
#include "process.h"

void sched_init(void);
void sched_add_thread(thread_t *t);
void sched_yield(void);         // voluntary switch
void sched_idle(void);          // kmain ends here: run ready threads, hlt when there are none
/* New threads start in thread_entry_trampoline, which calls entry with interrupts enabled. */
void sched_prepare_thread_context(thread_t *thread, uint8_t *stack_top, void (*entry)(void));
void sched_block_current(uint64_t wake_tick); // block until sched_wake() or tick_count >= wake_tick (0 = no timeout)
void sched_wake(thread_t *thread);            // make a blocked thread runnable again
thread_t *sched_current(void);  // currently running thread
thread_t *sched_run_queue_head(void); // head of circular run queue (for ps)

// Assembly context switch (context_switch.asm)
extern void context_switch(thread_ctx_t *old_ctx,
                            thread_ctx_t *new_ctx,
                            uint64_t      new_cr3);

// Wait queues: block until condition(context) is true; drivers wake waiters from interrupt handlers.
typedef struct {
    thread_t *head;
} wait_queue_t;

#define WAIT_QUEUE_INITIALIZER { NULL }

/* condition runs with the scheduler lock held and interrupts off: keep it a cheap read. */
void wait_queue_wait(wait_queue_t *queue, int (*condition)(void *context), void *context);
/* Same, but gives up once tick_count reaches deadline_tick (0 = never); returns the final condition value. */
int  wait_queue_wait_timeout(wait_queue_t *queue, int (*condition)(void *context), void *context, uint64_t deadline_tick);
void wait_queue_wake_all(wait_queue_t *queue);
/* Sleeps until tick_count reaches deadline_tick; the idle context halts instead of blocking. */
void sched_sleep_until(uint64_t deadline_tick);
