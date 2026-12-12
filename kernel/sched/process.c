/*
 * kernel/sched/process.c — Process and thread lifecycle for OcarinaOs
 *
 * Implements the three functions declared in kernel/sched/process.h:
 *   process_create()  — allocate a PCB + fresh pagemap
 *   thread_create()   — allocate a TCB + kernel stack, wire entry point
 *   thread_exit()     — mark the calling thread dead and yield
 *
 * ── Memory layout ────────────────────────────────────────────────────────────
 * Each process gets its own page map (vmm_create_pagemap), which starts as a
 * clone of the kernel mappings so the kernel remains accessible after a
 * context switch. Each thread gets KSTACK_PAGES of kernel stack (more via thread_create_with_stack()).
 * The stack pointer stored in thread_ctx_t.rsp is set to the TOP of that page
 * (stacks grow downward on x86-64).  When thread_create() is called with a
 * kernel entry function, context_switch() will begin executing entry() on the
 * first dispatch.
 *
 * ── Context switch contract ───────────────────────────────────────────────────
 * context_switch (kernel/sched/context_switch.asm) saves/restores the six
 * callee-saved registers (RBX, RBP, R12–R15) plus RSP.  On first dispatch the
 * saved RSP points to a synthetic frame:
 *
 *   [rsp+0]  return address → entry function
 *
 * so when context_switch does its final RET it jumps straight into entry().
 */

#include "process.h"
#include "../mm/vmm.h"
#include "../mm/pmm.h"
#include "../mm/heap.h"
#include "platform/serial.h"
#include <stdint.h>
#include <stddef.h>

/* ── Global counters ─────────────────────────────────────────────────────── */
uint64_t g_next_pid = 1;   /* exported so syscalls.c can read child PID */
static uint64_t g_next_tid = 1;

/* ── Kernel stack size ───────────────────────────────────────────────────── */
#define KSTACK_PAGES  1                        /* 4 KiB per thread           */

/* ── process_create ──────────────────────────────────────────────────────── */
process_t *process_create(personality_t personality)
{
    process_t *proc = (process_t *)kmalloc(sizeof(process_t));
    if (!proc) {
        serial_puts("[PROC] OOM allocating PCB\n");
        return (void*)0;
    }

    /* Zero the whole struct so union padding, fdt pointers, etc. start NULL */
    uint8_t *p = (uint8_t *)proc;
    for (int i = 0; i < (int)sizeof(process_t); i++) p[i] = 0;

    proc->pid         = g_next_pid++;
    proc->personality = personality;
    proc->threads     = (void*)0;
    proc->next        = (void*)0;
    proc->capabilities = 0;

    /* Kernel threads share the kernel pagemap; user processes get a fresh one
     * that inherits all kernel mappings via vmm_create_pagemap(). */
    if (personality == PERSONALITY_KERNEL) {
        proc->pagemap = vmm_new_pagemap();
    } else {
        proc->pagemap = vmm_new_pagemap();
        if (!proc->pagemap) {
            serial_puts("[PROC] Failed to create pagemap\n");
            kfree(proc);
            return (void*)0;
        }
    }

    return proc;
}

/* ── thread_create ───────────────────────────────────────────────────────── */
thread_t *thread_create(process_t *proc, void (*entry)(void))
{
    return thread_create_with_stack(proc, entry, KSTACK_PAGES);
}

thread_t *thread_create_with_stack(process_t *proc, void (*entry)(void), uint64_t stack_pages)
{
    if (!proc || !entry || !stack_pages) return (void*)0;
    uint64_t stack_size = stack_pages * 4096ULL;

    thread_t *t = (thread_t *)kmalloc(sizeof(thread_t));
    if (!t) {
        serial_puts("[PROC] OOM allocating TCB\n");
        return (void*)0;
    }

    /* Zero TCB */
    uint8_t *p = (uint8_t *)t;
    for (int i = 0; i < (int)sizeof(thread_t); i++) p[i] = 0;

    void *stack_phys = pmm_alloc_contiguous(stack_pages);
    if (!stack_phys) {
        serial_puts("[PROC] OOM allocating kernel stack\n");
        kfree(t);
        return (void*)0;
    }

    /* The kernel operates in the HHDM, so the virtual address of the
     * physical page is phys_to_virt(stack_phys).  We store the pointer
     * to the TOP of the stack (stacks grow downward). */
    uint8_t *stack_virt = (uint8_t *)phys_to_virt((uint64_t)stack_phys);
    uint8_t *stack_top  = stack_virt + stack_size;

    /* Build a minimal synthetic frame so context_switch() can do a RET
     * straight into entry() on first dispatch.
     *
     * Stack layout before first context_switch RET:
     *   stack_top - 8   ← return address (entry function pointer)
     *
     * RSP is set to point at this return address slot.
     */
    stack_top -= 8;
    *(uint64_t *)stack_top = (uint64_t)entry;

    t->tid          = g_next_tid++;
    t->state        = THREAD_READY;
    t->kernel_stack = stack_virt + stack_size;
    t->process      = proc;
    t->next         = (void*)0;
    t->user_rip     = 0;
    t->user_rsp     = 0;

    /* All callee-saved regs start at zero; RSP points at our fake frame */
    t->ctx.rbx = 0; t->ctx.rbp = 0;
    t->ctx.r12 = 0; t->ctx.r13 = 0;
    t->ctx.r14 = 0; t->ctx.r15 = 0;
    t->ctx.rsp = (uint64_t)stack_top;

    /* Append thread to process thread list */
    if (!proc->threads) {
        proc->threads = t;
    } else {
        thread_t *cur = proc->threads;
        while (cur->next) cur = cur->next;
        cur->next = t;
    }

    return t;
}

/* ── process_fork ─────────────────────────────────────────────────────────── */
extern void *fd_table_copy(void *src);   /* defined in kernel/linux/fd.c */

process_t *process_fork(process_t *parent)
{
    if (!parent) return (void*)0;

    process_t *child = (process_t *)kmalloc(sizeof(process_t));
    if (!child) { serial_puts("[PROC] OOM fork PCB\n"); return (void*)0; }

    uint8_t *pb = (uint8_t *)child;
    for (int i = 0; i < (int)sizeof(process_t); i++) pb[i] = 0;

    child->pid            = g_next_pid++;
    child->parent_pid     = parent->pid;
    child->personality    = parent->personality;
    child->shared_pagemap = 1;
    child->pagemap        = parent->pagemap;   /* vfork: share page tables */
    child->capabilities   = parent->capabilities;

    child->pdata.linux    = parent->pdata.linux;
    child->pdata.linux.fdt = fd_table_copy(parent->pdata.linux.fdt);

    return child;
}

/* ── thread_exit ─────────────────────────────────────────────────────────── */
void thread_exit(void)
{
    extern thread_t *sched_current(void);
    extern void      sched_yield(void);

    thread_t *t = sched_current();
    if (t) {
        t->state = THREAD_DEAD;
        if (t->process) t->process->zombie = 1;   /* unblocks waitpid() */
    }

    sched_yield();
    for (;;) __asm__ volatile ("hlt");
}