/* kernel/sched/process.c — process and thread lifecycle, hashed PID/TID lookup (see docs/kernel/scheduler.md). */
#include "process.h"
#include "sched.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"
#include "mm/virtual/kernel_stack.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/serial.h"
#include <stdint.h>
#include <stddef.h>

/* PIDs and TIDs share one counter: the first thread of a process gets tid == pid, as Linux requires. */
#define INIT_PROCESS_ID 1   /* reserved for /sbin/init (process_create_init) */
static uint64_t next_task_id = INIT_PROCESS_ID + 1;
static slab_cache_t thread_cache = SLAB_CACHE(thread_t);

#define FPU_CONTROL_WORD_DEFAULT  0x037F   /* x87 FCW after FNINIT */
#define MXCSR_DEFAULT             0x1F80   /* all SSE exceptions masked */
#define FXSAVE_MXCSR_OFFSET       24
#define IDENTIFIER_BUCKETS        256      /* power of two: the bucket is the low bits of the ID */

static process_t *process_buckets[IDENTIFIER_BUCKETS];
static thread_t  *thread_buckets[IDENTIFIER_BUCKETS];
static spinlock_t identifier_lock = SPINLOCK_INITIALIZER;
static void (*release_hooks[PERSONALITY_COUNT])(process_t *process);

static uint64_t identifier_bucket(uint64_t identifier) { return identifier & (IDENTIFIER_BUCKETS - 1); }

static void memory_zero(void *destination, size_t length) {
    uint8_t *bytes = destination;
    for (size_t index = 0; index < length; index++) bytes[index] = 0;
}

static uint64_t allocate_task_id(void) {
    return __atomic_fetch_add(&next_task_id, 1, __ATOMIC_RELAXED);
}

static process_t *process_create_with_identifier(personality_t personality, uint64_t pid) {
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
    process->pid = pid;
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    process->identifier_next = process_buckets[identifier_bucket(process->pid)];
    process_buckets[identifier_bucket(process->pid)] = process;
    spinlock_release_restore(&identifier_lock, flags);
    return process;
}

process_t *process_create(personality_t personality) {
    return process_create_with_identifier(personality, allocate_task_id());
}

process_t *process_create_init(personality_t personality) {
    return process_create_with_identifier(personality, INIT_PROCESS_ID);
}

void process_set_release_hook(personality_t personality, void (*hook)(process_t *process)) {
    release_hooks[personality] = hook;
}

void process_unpublish(process_t *process) {
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    process_t **link = &process_buckets[identifier_bucket(process->pid)];
    while (*link && *link != process) link = &(*link)->identifier_next;
    if (*link) *link = process->identifier_next;
    spinlock_release_restore(&identifier_lock, flags);
}

/* A Linux process has already released its address space and points at the kernel page map then. */
void process_release(process_t *process) {
    if (release_hooks[process->personality]) release_hooks[process->personality](process);
    if (process->pagemap != kernel_pagemap) vmm_release_user_pagemap(process->pagemap);
    process_unpublish(process);
    kfree(process);
}

void process_exit_current(int exit_code) {
    process_t *process = sched_current()->process;
    process->exit_code = exit_code;
    serial_puts("[PROC] pid ");
    serial_put_decimal(process->pid);
    serial_puts(" exited with status 0x");
    serial_put_hex((uint32_t)exit_code, 8);
    serial_puts("\n");
    thread_exit();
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

thread_t *thread_allocate(process_t *process, void (*entry)(void)) {
    if (!process || !entry) return NULL;
    thread_t *thread = slab_allocate(&thread_cache);
    if (!thread) {
        serial_puts("[PROC] OOM allocating TCB\n");
        return NULL;
    }
    memory_zero(thread, sizeof(thread_t));
    uint8_t *stack_top = kernel_stack_allocate();
    if (!stack_top) {
        serial_puts("[PROC] OOM allocating kernel stack\n");
        kfree(thread);
        return NULL;
    }

    /* Default FPU/SSE state, restored by FXRSTOR on first dispatch. */
    *(uint16_t *)thread->fpu_state = FPU_CONTROL_WORD_DEFAULT;
    *(uint32_t *)(thread->fpu_state + FXSAVE_MXCSR_OFFSET) = MXCSR_DEFAULT;

    thread->state        = THREAD_READY;
    thread->kernel_stack = stack_top;
    thread->process      = process;
    sched_initialize_thread(thread);
    sched_prepare_thread_context(thread, stack_top, entry);
    return thread;
}

void thread_attach(thread_t *thread) {
    process_t *process = thread->process;
    thread->tid = process->threads ? allocate_task_id() : process->pid;
    thread_t **link = &process->threads;
    while (*link) link = &(*link)->process_next;
    *link = thread;
    uint64_t flags = spinlock_acquire_save(&identifier_lock);
    thread->identifier_next = thread_buckets[identifier_bucket(thread->tid)];
    thread_buckets[identifier_bucket(thread->tid)] = thread;
    spinlock_release_restore(&identifier_lock, flags);
}

thread_t *thread_create(process_t *process, void (*entry)(void)) {
    thread_t *thread = thread_allocate(process, entry);
    if (thread) thread_attach(thread);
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
    kernel_stack_free(thread->kernel_stack);
    kfree(thread);
}

void thread_release_finished(thread_t *thread) {
    process_t *process = thread->process;
    thread_destroy(thread);
    if (!process->threads) process_release(process);
}

/* The CPU that switches away from the dead thread hands it to the reaper (docs/kernel/scheduler.md, "Thread teardown"). */
void thread_exit(void) {
    sched_current()->state = THREAD_DEAD;
    sched_yield();
    __builtin_unreachable();
}
