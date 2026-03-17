/* kernel/sched/sched.c — round-robin scheduler (process lifecycle in process.c) */
#include "sched.h"
#include "platform/serial.h"
#include "cpu/per_cpu.h"
#include "cpu/gdt.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define KERNEL_STACK_SIZE 4096  // one physical page

// ── Run queue (simple circular linked list) ───────────────────────────────────

static thread_t *run_queue = NULL;   // head of ready queue
static thread_t *current   = NULL;   // currently running thread
static thread_t  idle_thread;        // fallback idle thread
static uint8_t   idle_stack[KERNEL_STACK_SIZE] __attribute__((aligned(16)));
static process_t idle_process;

static void idle_fn(void) {
    for (;;) __asm__ volatile ("hlt");
}

// ── Queue helpers ─────────────────────────────────────────────────────────────

void sched_add_thread(thread_t *t) {
    t->state = THREAD_READY;
    if (!run_queue) {
        run_queue = t;
        t->next   = t;
    } else {
        // Insert before head (tail insertion)
        thread_t *tail = run_queue;
        while (tail->next != run_queue) tail = tail->next;
        tail->next = t;
        t->next    = run_queue;
    }
}

static void dequeue_current(void) {
    if (!run_queue || !current) return;
    if (current->state != THREAD_READY && current->state != THREAD_RUNNING) {
        // Remove from queue
        thread_t *t = run_queue;
        if (t == current) {
            if (t->next == t) { run_queue = NULL; return; }
            run_queue = t->next;
            thread_t *tail = run_queue;
            while (tail->next != t) tail = tail->next;
            tail->next = run_queue;
        } else {
            while (t->next != current) t = t->next;
            t->next = current->next;
        }
    }
}

// ── Scheduler ─────────────────────────────────────────────────────────────────

thread_t *sched_current(void) { return current; }

static void do_switch(thread_t *next) {
    if (next == current) return;

    thread_t *prev = current;
    current = next;
    current->state = THREAD_RUNNING;

    // Keep per_cpu and TSS in sync so that syscall entry and hardware
    // interrupts from ring 3 always land on the correct kernel stack.
    uint64_t kstack_top = (uint64_t)next->kernel_stack;
    per_cpu_data.kernel_rsp = kstack_top;
    gdt_set_tss_rsp0(kstack_top);

    // per_cpu_data.user_rsp is written by syscall_entry for the currently
    // running thread.  If we yield from inside a syscall handler, the next
    // thread may also do a syscall and overwrite that slot.  When control
    // returns to the original thread its SYSRET will restore the wrong RSP.
    // Fix: treat user_rsp as per-thread state, not per-CPU state.
    prev->saved_user_rsp    = per_cpu_data.user_rsp;
    per_cpu_data.user_rsp   = next->saved_user_rsp;

    uint64_t cr3 = (uint64_t)next->process->pagemap;
    context_switch(&prev->ctx, &next->ctx, cr3);
}

void sched_tick(void) {
    dequeue_current();

    // No ready threads → switch to idle
    if (!run_queue) {
        do_switch(&idle_thread);
        return;
    }

    // Round-robin: find next ready thread
    thread_t *next = run_queue;
    thread_t *start = run_queue;
    while (next->state != THREAD_READY && next->state != THREAD_RUNNING) {
        next = next->next;
        if (next == start) { next = &idle_thread; break; }
    }
    if (next != &idle_thread)
        run_queue = next->next != next ? next->next : run_queue;

    do_switch(next);
}

void sched_yield(void) {
    sched_tick();
}

thread_t *sched_run_queue_head(void) {
    return run_queue;
}

// ── Init ──────────────────────────────────────────────────────────────────────

void sched_init(void) {
    // Set up idle process / thread
    idle_process.pid         = 0;
    idle_process.personality = PERSONALITY_KERNEL;
    idle_process.pagemap     = kernel_pagemap;

    idle_thread.tid          = 0;
    idle_thread.state        = THREAD_RUNNING;
    idle_thread.process      = &idle_process;
    idle_thread.next         = &idle_thread;
    idle_thread.kernel_stack = idle_stack + KERNEL_STACK_SIZE;

    // Bootstrap idle context: RSP points to top of idle stack
    // Entry will be set when idle_fn is first scheduled
    idle_thread.ctx.rsp = (uint64_t)(idle_stack + KERNEL_STACK_SIZE);

    // Push idle_fn address onto idle stack so context_switch returns into it
    uint64_t *sp = (uint64_t *)(idle_stack + KERNEL_STACK_SIZE);
    *--sp = (uint64_t)idle_fn;
    idle_thread.ctx.rsp = (uint64_t)sp;

    current = &idle_thread;

    serial_puts("[SCHED] Scheduler initialized.\n");
}