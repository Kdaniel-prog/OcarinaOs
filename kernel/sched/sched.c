/* kernel/sched/sched.c — round-robin scheduler, wait queues and the idle loop (process lifecycle in process.c) */
#include "sched.h"
#include "platform/serial.h"
#include "cpu/per_cpu.h"
#include "cpu/gdt.h"
#include "cpu/spinlock.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

// One lock guards the run queue, every wait queue and thread states (see docs/drivers/platform.md).
static spinlock_t scheduler_lock = SPINLOCK_INITIALIZER;

static thread_t *run_queue = NULL;   // circular list, head = next candidate
static thread_t *current   = NULL;   // threads run on the bootstrap CPU only for now
static thread_t  idle_thread;        // kmain's boot context; never on the run queue
static process_t idle_process;

extern void thread_entry_trampoline(void);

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

/* Entered with scheduler_lock held and interrupts off; the lock passes to the next thread, which releases it. */
static void sched_switch_locked(uint64_t flags) {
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

    // per_cpu_data.user_rsp is per thread: a thread may yield inside a syscall (see process.h).
    previous->saved_user_rsp = per_cpu_data.user_rsp;
    per_cpu_data.user_rsp    = next->saved_user_rsp;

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

thread_t *sched_run_queue_head(void) {
    return run_queue;
}

// ── Wait queues ───────────────────────────────────────────────────────────────

void wait_queue_wait(wait_queue_t *queue, int (*condition)(void *context), void *context) {
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&scheduler_lock);
        if (condition(context)) {
            spinlock_release_restore(&scheduler_lock, flags);
            return;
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
        sched_switch_locked(flags);
    }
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
