/* kernel/sched/process.c — process and thread lifecycle, hashed PID/TID lookup (see docs/scheduler.md). */
#include "process.h"
#include "sched.h"
#include "../mm/vmm.h"
#include "../mm/pmm.h"
#include "../mm/heap.h"
#include "cpu/spinlock.h"
#include "platform/serial.h"
#include <stdint.h>
#include <stddef.h>

/* PIDs and TIDs share one counter: the first thread of a process gets tid == pid, as Linux requires. */
static uint64_t next_task_id = 1;
static slab_cache_t thread_cache = SLAB_CACHE(thread_t);

/* Kernel stack: 16 KiB, the bottom 512 bytes hold the thread's FXSAVE area. */
#define KERNEL_STACK_PAGES        4
#define KERNEL_STACK_SIZE         (KERNEL_STACK_PAGES * 4096ULL)
#define FPU_STATE_SIZE            512
#define FPU_CONTROL_WORD_DEFAULT  0x037F   /* x87 FCW after FNINIT */
#define MXCSR_DEFAULT             0x1F80   /* all SSE exceptions masked */
#define FXSAVE_MXCSR_OFFSET       24
#define IDENTIFIER_BUCKETS        256      /* power of two: the bucket is the low bits of the ID */

static process_t *process_buckets[IDENTIFIER_BUCKETS];
static thread_t  *thread_buckets[IDENTIFIER_BUCKETS];
static spinlock_t identifier_lock = SPINLOCK_INITIALIZER;

static uint64_t identifier_bucket(uint64_t identifier) { return identifier & (IDENTIFIER_BUCKETS - 1); }

static void memory_zero(void *destination, size_t length) {
    uint8_t *bytes = destination;
    for (size_t index = 0; index < length; index++) bytes[index] = 0;
}

static uint64_t allocate_task_id(void) {
    return __atomic_fetch_add(&next_task_id, 1, __ATOMIC_RELAXED);
}

process_t *process_create(personality_t personality) {
    process_t *process = kmalloc(sizeof(process_t));
    if (!process) {
        serial_puts("[PROC] OOM allocating PCB\n");
        return NULL;
    }
    memory_zero(process, sizeof(process_t));
    process->personality = personality;
    process->pagemap = vmm_new_pagemap();
    if (!process->pagemap) {
        serial_puts("[PROC] Failed to create pagemap\n");
        kfree(process);
        return NULL;
    }
    process->pid = allocate_task_id();
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    process->identifier_next = process_buckets[identifier_bucket(process->pid)];
    process_buckets[identifier_bucket(process->pid)] = process;
    spinlock_release_restore(&identifier_lock, flags);
    return process;
}

void process_destroy(process_t *process) {
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    process_t **link = &process_buckets[identifier_bucket(process->pid)];
    while (*link && *link != process) link = &(*link)->identifier_next;
    if (*link) *link = process->identifier_next;
    spinlock_release_restore(&identifier_lock, flags);
    kfree(process);
}

process_t *process_find_by_id(uint64_t pid) {
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    process_t *process = process_buckets[identifier_bucket(pid)];
    while (process && process->pid != pid) process = process->identifier_next;
    spinlock_release_restore(&identifier_lock, flags);
    return process;
}

thread_t *thread_find_by_id(uint64_t tid) {
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    thread_t *thread = thread_buckets[identifier_bucket(tid)];
    while (thread && thread->tid != tid) thread = thread->identifier_next;
    spinlock_release_restore(&identifier_lock, flags);
    return thread;
}

thread_t *thread_create(process_t *process, void (*entry)(void)) {
    if (!process || !entry) return NULL;
    thread_t *thread = slab_allocate(&thread_cache);
    if (!thread) {
        serial_puts("[PROC] OOM allocating TCB\n");
        return NULL;
    }
    memory_zero(thread, sizeof(thread_t));
    void *stack_physical = pmm_alloc_contiguous(KERNEL_STACK_PAGES);
    if (!stack_physical) {
        serial_puts("[PROC] OOM allocating kernel stack\n");
        kfree(thread);
        return NULL;
    }
    uint8_t *stack_base = (uint8_t *)phys_to_virt((uint64_t)stack_physical);
    uint8_t *stack_top  = stack_base + KERNEL_STACK_SIZE;

    /* Default FPU/SSE state, restored by FXRSTOR on first dispatch. */
    memory_zero(stack_base, FPU_STATE_SIZE);
    *(uint16_t *)stack_base = FPU_CONTROL_WORD_DEFAULT;
    *(uint32_t *)(stack_base + FXSAVE_MXCSR_OFFSET) = MXCSR_DEFAULT;

    thread->tid          = process->threads ? allocate_task_id() : process->pid;
    thread->state        = THREAD_READY;
    thread->kernel_stack = stack_top;
    thread->fpu_state    = stack_base;
    thread->process      = process;
    sched_initialize_thread(thread);
    sched_prepare_thread_context(thread, stack_top, entry);

    thread_t **link = &process->threads;
    while (*link) link = &(*link)->process_next;
    *link = thread;
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    thread->identifier_next = thread_buckets[identifier_bucket(thread->tid)];
    thread_buckets[identifier_bucket(thread->tid)] = thread;
    spinlock_release_restore(&identifier_lock, flags);
    return thread;
}

void thread_destroy(thread_t *thread) {
    process_t *process = thread->process;
    thread_t **link = &process->threads;
    while (*link && *link != thread) link = &(*link)->process_next;
    if (*link) *link = thread->process_next;
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    link = &thread_buckets[identifier_bucket(thread->tid)];
    while (*link && *link != thread) link = &(*link)->identifier_next;
    if (*link) *link = thread->identifier_next;
    spinlock_release_restore(&identifier_lock, flags);
    pmm_free_contiguous((void *)virt_to_phys(thread->fpu_state), KERNEL_STACK_PAGES);
    kfree(thread);
}

void thread_release_finished(thread_t *thread) {
    process_t *process = thread->process;
    thread_destroy(thread);
    if (process->threads || process->personality != PERSONALITY_KERNEL) return;
    pmm_free(process->pagemap);
    process_destroy(process);
}

/* The CPU that switches away from the dead thread hands it to the reaper (docs/scheduler.md, "Thread teardown"). */
void thread_exit(void) {
    sched_current()->state = THREAD_DEAD;
    sched_yield();
    __builtin_unreachable();
}
