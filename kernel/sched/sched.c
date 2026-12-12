/* kernel/sched/sched.c — round-robin scheduler, wait queues and the idle loop (process lifecycle in process.c) */
#include "sched.h"
#include "platform/serial.h"
#include "cpu/per_cpu.h"
#include "cpu/gdt.h"
#include "cpu/spinlock.h"
#include "cpu/msr.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

// One lock guards the run queue, every wait queue and thread states (see docs/drivers/platform.md).
static spinlock_t scheduler_lock = SPINLOCK_INITIALIZER;

static thread_t *run_queue = NULL;   // circular list, head = next candidate
static thread_t *current   = NULL;   // threads run on the bootstrap CPU only for now
static thread_t  idle_thread;        // kmain's boot context; never on the run queue
static process_t idle_process;

extern void thread_entry_trampoline(void);
extern volatile uint64_t tick_count;   // hal/platform/system_timer.c
static thread_t *sleeping_threads = NULL;   // threads in sched_block_current() with a deadline


// ── Run queue (caller holds scheduler_lock) ───────────────────────────────────

static void run_queue_insert(thread_t *thread) {
    if (!run_queue) {
        run_queue    = thread;
        thread->next = thread;
        return;
    }
    thread_t *tail = run_queue;
    while (tail->next != run_queue) tail = tail->next;
    tail->next   = thread;
    thread->next = run_queue;
}

static void run_queue_remove(thread_t *thread) {
    if (!run_queue) return;
    if (run_queue == thread && thread->next == thread) {
        run_queue = NULL;
        return;
    }
    thread_t *previous = run_queue;
    while (previous->next != thread) {
        previous = previous->next;
        if (previous == run_queue) return;
    }
    previous->next = thread->next;
    if (run_queue == thread) run_queue = thread->next;
}

static thread_t *run_queue_take_next_ready(void) {
    if (!run_queue) return NULL;
    thread_t *candidate = run_queue;
    do {
        if (candidate->state == THREAD_READY) {
            run_queue = candidate->next;
            return candidate;
        }
        candidate = candidate->next;
    } while (candidate != run_queue);
    return NULL;
}

// ── Switching ─────────────────────────────────────────────────────────────────

thread_t *sched_current(void) { return current; }

// ── Timed blocking (Linux personality sleeps: docs/linux-abi.md) ─────────────

/* Wakes threads whose sched_block_current deadline passed; caller holds scheduler_lock. */
static void wake_expired_sleepers(void) {
    thread_t **link = &sleeping_threads;
    while (*link) {
        thread_t *thread = *link;
        if (tick_count < thread->wake_tick) { link = &thread->sleep_next; continue; }
        *link = thread->sleep_next;
        thread->sleep_next = NULL;
        thread->wake_tick  = 0;
        if (thread->state == THREAD_BLOCKED) { thread->state = THREAD_READY; run_queue_insert(thread); }
    }
}

static void sleep_list_remove(thread_t *thread) {
    thread_t **link = &sleeping_threads;
    while (*link && *link != thread) link = &(*link)->sleep_next;
    if (*link) *link = thread->sleep_next;
    thread->sleep_next = NULL;
    thread->wake_tick  = 0;
}

/* Entered with scheduler_lock held and interrupts off; the lock passes to the next thread, which releases it. */
static void sched_switch_locked(uint64_t flags) {
    if (sleeping_threads) wake_expired_sleepers();
    if (current != &idle_thread) {
        if (current->state == THREAD_RUNNING) current->state = THREAD_READY;
        else if (current->state != THREAD_READY) run_queue_remove(current);
    }
    thread_t *next = run_queue_take_next_ready();
    if (!next) next = (current->state == THREAD_READY) ? current : &idle_thread;
    if (next == current) {
        current->state = THREAD_RUNNING;
        spinlock_release_restore(&scheduler_lock, flags);
        return;
    }

    thread_t *previous = current;
    current = next;
    current->state = THREAD_RUNNING;

    // Syscall entry and ring-3 interrupts must land on the incoming thread's kernel stack.
    if (next->kernel_stack) {
        uint64_t kernel_stack_top = (uint64_t)next->kernel_stack;
        per_cpu_data.kernel_rsp = kernel_stack_top;
        gdt_set_tss_rsp0(kernel_stack_top);
    }

    // The kernel never touches SSE, so the live FPU registers belong to the previous thread's user code.
    if (previous->fpu_state) __asm__ volatile ("fxsave (%0)" :: "r"(previous->fpu_state) : "memory");
    if (next->fpu_state)     __asm__ volatile ("fxrstor (%0)" :: "r"(next->fpu_state) : "memory");
    msr_write(MSR_FS_BASE, next->fs_base);

    context_switch(&previous->ctx, &next->ctx, (uint64_t)next->process->pagemap);
    spinlock_release_restore(&scheduler_lock, flags);
}

/* First code of every new thread (called from thread_entry_trampoline): finish the switch that started it. */
void sched_thread_start(void) {
    spinlock_release(&scheduler_lock);
    __asm__ volatile("sti");
}

void sched_prepare_thread_context(thread_t *thread, uint8_t *stack_top, void (*entry)(void)) {
    stack_top -= sizeof(uint64_t);
    *(uint64_t *)stack_top = (uint64_t)thread_entry_trampoline;
    thread->ctx = (thread_ctx_t){0};
    thread->ctx.rbx = (uint64_t)entry;
    thread->ctx.rsp = (uint64_t)stack_top;
}

void sched_add_thread(thread_t *thread) {
    uint64_t flags = spinlock_acquire_save(&scheduler_lock);
    thread->state = THREAD_READY;
    run_queue_insert(thread);
    spinlock_release_restore(&scheduler_lock, flags);
}

void sched_yield(void) {
    uint64_t flags = spinlock_acquire_save(&scheduler_lock);
    sched_switch_locked(flags);
}

void sched_block_current(uint64_t wake_tick) {
    uint64_t flags = spinlock_acquire_save(&scheduler_lock);
    current->state     = THREAD_BLOCKED;
    current->wake_tick = wake_tick;
    if (wake_tick) { current->sleep_next = sleeping_threads; sleeping_threads = current; }
    sched_switch_locked(flags);
}

void sched_wake(thread_t *thread) {
    uint64_t flags = spinlock_acquire_save(&scheduler_lock);
    if (thread->state == THREAD_BLOCKED) {
        if (thread->wake_tick) sleep_list_remove(thread);
        thread->state = THREAD_READY;
        run_queue_insert(thread);
    }
    spinlock_release_restore(&scheduler_lock, flags);
}

thread_t *sched_run_queue_head(void) {
    return run_queue;
}

// ── Wait queues ───────────────────────────────────────────────────────────────

static void wait_queue_remove(wait_queue_t *queue, thread_t *thread) {
    thread_t **link = &queue->head;
    while (*link && *link != thread) link = &(*link)->wait_next;
    if (*link) *link = thread->wait_next;
    thread->wait_next = NULL;
}

int wait_queue_wait_timeout(wait_queue_t *queue, int (*condition)(void *context), void *context, uint64_t deadline_tick) {
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&scheduler_lock);
        int satisfied = condition(context);
        if (satisfied || (deadline_tick && tick_count >= deadline_tick)) {
            spinlock_release_restore(&scheduler_lock, flags);
            return satisfied;
        }
        if (current == &idle_thread) {
            // The idle context cannot block: sleep until the next interrupt, then re-check.
            spinlock_release(&scheduler_lock);
            __asm__ volatile("sti; hlt");
            interrupts_restore(flags);
            continue;
        }
        current->state     = THREAD_BLOCKED;
        current->wait_next = queue->head;
        queue->head        = current;
        if (deadline_tick) {
            current->wake_tick  = deadline_tick;
            current->sleep_next = sleeping_threads;
            sleeping_threads    = current;
        }
        sched_switch_locked(flags);
        // A timeout leaves the thread on the queue, a wake-up leaves it on the sleep list: unlink both.
        flags = spinlock_acquire_save(&scheduler_lock);
        wait_queue_remove(queue, current);
        if (current->wake_tick) sleep_list_remove(current);
        spinlock_release_restore(&scheduler_lock, flags);
    }
}

void wait_queue_wait(wait_queue_t *queue, int (*condition)(void *context), void *context) {
    wait_queue_wait_timeout(queue, condition, context, 0);
}

static int sched_never(void *context) {
    (void)context;
    return 0;
}

void sched_sleep_until(uint64_t deadline_tick) {
    wait_queue_t nobody_wakes = WAIT_QUEUE_INITIALIZER;
    wait_queue_wait_timeout(&nobody_wakes, sched_never, NULL, deadline_tick);
}

void wait_queue_wake_all(wait_queue_t *queue) {
    uint64_t flags = spinlock_acquire_save(&scheduler_lock);
    thread_t *thread = queue->head;
    queue->head = NULL;
    while (thread) {
        thread_t *following = thread->wait_next;
        thread->wait_next = NULL;
        if (thread->state == THREAD_BLOCKED) {
            thread->state = THREAD_READY;
            run_queue_insert(thread);
        }
        thread = following;
    }
    spinlock_release_restore(&scheduler_lock, flags);
}

// ── Idle ──────────────────────────────────────────────────────────────────────

static int run_queue_has_ready_thread(void) {
    if (!run_queue) return 0;
    thread_t *candidate = run_queue;
    do {
        if (candidate->state == THREAD_READY) return 1;
        candidate = candidate->next;
    } while (candidate != run_queue);
    return 0;
}

void sched_idle(void) {
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&scheduler_lock);
        if (sleeping_threads) wake_expired_sleepers();
        if (run_queue_has_ready_thread()) {
            sched_switch_locked(flags);
            continue;
        }
        // sti takes effect after hlt starts, so a wake-up interrupt cannot slip in between.
        spinlock_release(&scheduler_lock);
        __asm__ volatile("sti; hlt");
    }
}

// ── Init ──────────────────────────────────────────────────────────────────────

void sched_init(void) {
    idle_process.pid         = 0;
    idle_process.personality = PERSONALITY_KERNEL;
    idle_process.pagemap     = kernel_pagemap;

    // The context is saved by the first switch away from kmain.
    idle_thread.tid     = 0;
    idle_thread.state   = THREAD_RUNNING;
    idle_thread.process = &idle_process;

    current = &idle_thread;

    serial_puts("[SCHED] Scheduler initialized.\n");
}
