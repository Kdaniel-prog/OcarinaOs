#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "compatibility/linux/signal/signalfd/signalfd.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "compatibility/linux/io_uring/io_uring.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/gdt.h"
#include "hal/cpu/cpu.h"
#include "compatibility/linux/system/umip.h"
#include "compatibility/linux/process/credentials/user_counts.h"
#include "hal/platform/serial.h"
#include "sched/sched.h"
#include "sched/kernel_lock.h"
#include "mm/heap/heap.h"
#include <stddef.h>

/* Signal delivery follows arch/x86/kernel/signal.c: see docs/kernel/linux-abi.md ("Signals"). */

#define SIGNAL_BIT(signal)   (1ULL << ((signal) - 1))
#define UNBLOCKABLE_SIGNALS  (SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(SIGSTOP))
#define WAIT_STATUS_CORE     0x80
#define RED_ZONE_SIZE        128
#define FXSAVE_SIZE          512
#define FXSAVE_ALIGNMENT     64
#define FXSAVE_MXCSR_OFFSET  24
#define MXCSR_VALID_BITS     0xFFFF
#define USER_RFLAGS_MASK     0x254DD5   /* CF PF AF ZF SF TF DF OF AC ID: what sigreturn may restore */
#define RFLAGS_DEFAULT       0x202
#define RFLAGS_TRAP          0x100
#define RFLAGS_DIRECTION     0x400
#define RFLAGS_ALIGNMENT_CHECK 0x40000
#define SYSCALL_INSTRUCTION_LENGTH 2
#define SYSCALL_NUMBER_NONE  ((uint64_t)-1)   /* frame->vector after rt_sigreturn: never restart (Linux orig_ax = -1) */
#define SYNCHRONOUS_SIGNALS  (SIGNAL_BIT(SIGSEGV) | SIGNAL_BIT(SIGBUS) | SIGNAL_BIT(SIGILL) | SIGNAL_BIT(SIGTRAP) | \
                              SIGNAL_BIT(SIGFPE) | SIGNAL_BIT(SIGSYS))

#define EXCEPTION_DIVIDE        0
#define EXCEPTION_DEBUG         1
#define EXCEPTION_BREAKPOINT    3
#define EXCEPTION_INVALID_OPCODE 6
#define EXCEPTION_GENERAL_PROTECTION 13
#define EXCEPTION_PAGE_FAULT    14
#define EXCEPTION_X87           16
#define EXCEPTION_ALIGNMENT     17
#define EXCEPTION_SIMD          19
#define PAGE_FAULT_WRITE        (1 << 1)
#define PAGE_FAULT_INSTRUCTION  (1 << 4)

/* A signal taken for a handler: what build_signal_frame needs, copied out under the process lock. */
typedef struct signal_delivery {
    int                     signal;
    struct kernel_sigaction action;
    signal_information_t    information;
} signal_delivery_t;

typedef struct rt_signal_frame {
    uint64_t        return_address;   /* sa_restorer, popped by the handler's RET */
    struct ucontext context;
    siginfo_t       information;
} rt_signal_frame_t;

static int signal_valid(uint64_t signal) { return signal >= 1 && signal <= LINUX_SIGNAL_COUNT; }

static int default_ignored(int signal) {
    return signal == SIGCHLD || signal == SIGURG || signal == SIGWINCH || signal == SIGCONT;
}

#define STOP_SIGNALS (SIGNAL_BIT(SIGSTOP) | SIGNAL_BIT(SIGTSTP) | SIGNAL_BIT(SIGTTIN) | SIGNAL_BIT(SIGTTOU))

static int stop_signal(int signal) { return (STOP_SIGNALS & SIGNAL_BIT(signal)) != 0; }

static unsigned stopped_process_count;   /* processes in a group stop: orphaned-group checks are skipped while it is 0 */

static int default_dumps_core(int signal) {
    return signal == SIGQUIT || signal == SIGILL || signal == SIGTRAP || signal == SIGABRT ||
           signal == SIGBUS || signal == SIGFPE || signal == SIGSEGV || signal == SIGXCPU ||
           signal == SIGXFSZ || signal == SIGSYS;
}

static struct kernel_sigaction *action_of(linux_process_t *process, int signal) {
    return &process->signal_handlers->actions[signal - 1];
}

static int handler_ignores(linux_process_t *process, int signal) {
    uint64_t handler = action_of(process, signal)->sa_handler;
    return handler == SIG_IGN || (handler == SIG_DFL && default_ignored(signal));
}

/* Linux sig_ignored: a signal the target blocks is never dropped, since the handler may change before it is unblocked. */
static int signal_ignored(const linux_thread_t *target, int signal) {
    uint64_t blocked = __atomic_load_n(&target->blocked_signals, __ATOMIC_RELAXED) |
                       __atomic_load_n(&target->real_blocked_signals, __ATOMIC_RELAXED);
    if (blocked & SIGNAL_BIT(signal)) return 0;
    if (target->process->unkillable && action_of(target->process, signal)->sa_handler == SIG_DFL) return 1;
    return handler_ignores(target->process, signal);
}

static int real_time(int signal) { return signal >= SIGRTMIN; }

static void queue_unlink(signal_pending_t *pending, queued_signal_t *previous, queued_signal_t *entry) {
    if (previous) previous->next = entry->next; else pending->queue_head = entry->next;
    if (pending->queue_tail == entry) pending->queue_tail = previous;
}

/* Frees every queued instance of signal (0 = of every signal). */
static void queue_discard(signal_pending_t *pending, int signal) {
    queued_signal_t *previous = NULL, *entry = pending->queue_head;
    while (entry) {
        queued_signal_t *following = entry->next;
        if (signal && entry->signal != signal) { previous = entry; entry = following; continue; }
        queue_unlink(pending, previous, entry);
        user_signals_uncharge(entry->charged_uid);
        kfree(entry);
        entry = following;
    }
}

void signal_pending_clear(signal_pending_t *pending) {
    queue_discard(pending, 0);
    pending->mask = 0;
}

static void pending_discard(signal_pending_t *pending, int signal) {
    queue_discard(pending, signal);
    pending->mask &= ~SIGNAL_BIT(signal);
}

/* Linux __send_signal_locked: a standard signal pends once; every real-time one is queued, or loses its data when full. */
static int pending_add(signal_pending_t *pending, linux_process_t *process, int signal, const signal_information_t *information) {
    uint64_t bit = SIGNAL_BIT(signal);
    if (!real_time(signal)) {
        if (!(pending->mask & bit)) pending->information[signal - 1] = *information;
        pending->mask |= bit;
        return 0;
    }
    const credentials_t *owner = linux_process_credentials(process);
    int charged = owner ? user_signals_charge(owner->uid, process->resource_limits[RLIMIT_SIGPENDING].rlim_cur, information->code > 0) : -ENOMEM;
    queued_signal_t *entry = charged < 0 ? NULL : kmalloc(sizeof(queued_signal_t));
    if (!entry) {
        if (charged == 0) user_signals_uncharge(owner->uid);
        if (information->code != SI_USER) return -EAGAIN;
        pending->mask |= bit;
        return 0;
    }
    *entry = (queued_signal_t){ .signal = signal, .information = *information, .charged_uid = owner->uid };
    if (pending->queue_tail) pending->queue_tail->next = entry; else pending->queue_head = entry;
    pending->queue_tail = entry;
    pending->mask |= bit;
    return 0;
}

/* Linux collect_signal: the oldest instance; the bit stays set while another instance of the signal waits. */
static void pending_take(signal_pending_t *pending, int signal, signal_information_t *information) {
    pending->mask &= ~SIGNAL_BIT(signal);
    if (!real_time(signal)) { *information = pending->information[signal - 1]; return; }
    *information = (signal_information_t){ .code = SI_USER };
    queued_signal_t *previous = NULL, *entry = pending->queue_head;
    while (entry && entry->signal != signal) { previous = entry; entry = entry->next; }
    if (!entry) return;
    queue_unlink(pending, previous, entry);
    *information = entry->information;
    user_signals_uncharge(entry->charged_uid);
    kfree(entry);
    for (queued_signal_t *other = pending->queue_head; other; other = other->next)
        if (other->signal == signal) { pending->mask |= SIGNAL_BIT(signal); break; }
}

/* The source is read under the process lock: a sibling thread may change it with a lock-free sigaction. */
signal_handlers_t *signal_handlers_copy(const signal_handlers_t *source) {
    signal_handlers_t *handlers = kmalloc(sizeof(signal_handlers_t));
    if (!handlers) return NULL;
    process_lock_acquire();
    if (source) memory_copy(handlers, source, sizeof(signal_handlers_t));
    else memory_set(handlers, 0, sizeof(signal_handlers_t));
    process_lock_release();
    handlers->reference_count = 1;
    return handlers;
}

void signal_handlers_release(signal_handlers_t *handlers) {
    if (__atomic_sub_fetch(&handlers->reference_count, 1, __ATOMIC_ACQ_REL) == 0) kfree(handlers);
}

void signal_reset_on_exec(linux_process_t *process) {
    signal_handlers_t *own = __atomic_load_n(&process->signal_handlers->reference_count, __ATOMIC_ACQUIRE) > 1
                             ? signal_handlers_copy(process->signal_handlers) : NULL;
    process_lock_acquire();
    signal_handlers_t *shared = own ? process->signal_handlers : NULL;
    if (own) process->signal_handlers = own;
    for (int signal = 1; signal <= LINUX_SIGNAL_COUNT; signal++) {
        struct kernel_sigaction *action = action_of(process, signal);
        if (action->sa_handler != SIG_IGN) memory_set(action, 0, sizeof(*action));
    }
    process_lock_release();
    if (shared) signal_handlers_release(shared);
}

int signal_deliverable(linux_thread_t *thread) {
    uint64_t pending = thread->pending.mask | thread->process->shared_pending.mask;
    return thread->process->stopped || (pending & ~(thread->blocked_signals & ~UNBLOCKABLE_SIGNALS)) != 0 || cgroup_freeze_pending(thread);
}

int signal_fatal_pending(linux_thread_t *thread) {
    uint64_t pending = thread->pending.mask | thread->process->shared_pending.mask;
    return thread->killed || thread->process->group_exiting || (pending & SIGNAL_BIT(SIGKILL));
}

/* The fence orders the caller's flag or signal before the read of sleeping; linux_sleep_until publishes it first. */
void linux_thread_kick(thread_t *thread) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&thread->linux_thread->sleeping, __ATOMIC_SEQ_CST)) sched_wake(thread);
    else if (thread->on_cpu && thread != sched_current()) sched_request_reschedule(thread->cpu);
}

static void wake_for_signal(linux_thread_t *thread) {
    if (signal_deliverable(thread)) linux_thread_kick(thread->thread);
}

/* Tells the parent that process stopped or continued, unless it set SA_NOCLDSTOP; the waiting parent is woken either way. */
static void report_job_control(linux_process_t *process, int code, int signal) {
    linux_process_t *parent = process->parent;
    if (!parent) return;
    struct kernel_sigaction *action = action_of(parent, SIGCHLD);
    if (!(action->sa_flags & SA_NOCLDSTOP) && action->sa_handler != SIG_IGN) {
        const credentials_t *credentials = linux_process_credentials(process);
        signal_information_t information = { .code = code, .sender_pid = linux_pid(process), .status = signal,
                                             .sender_uid = credentials ? credentials->uid : 0 };
        signal_send_process(parent, SIGCHLD, &information);
    }
    linux_wait_queue_wake_all(&parent->child_events);
}

static void discard_everywhere(linux_process_t *process, uint64_t mask) {
    for (int signal = 1; signal <= LINUX_SIGNAL_COUNT; signal++) {
        if (!(mask & SIGNAL_BIT(signal))) continue;
        pending_discard(&process->shared_pending, signal);
        for (thread_t *thread = process->process->threads; thread; thread = thread->process_next)
            if (thread->linux_thread) pending_discard(&thread->linux_thread->pending, signal);
    }
}

/* SIGCONT resumes a group stop at once, even when blocked or ignored (Linux prepare_signal). */
static void resume_group(linux_process_t *process) {
    if (!process->stopped) return;
    process->stopped = 0;
    stopped_process_count--;
    process->stop_unreported = 0;
    process->continue_unreported = 1;
    linux_wait_queue_wake_all(&process->stop_waiters);
    report_job_control(process, CLD_CONTINUED, SIGCONT);
}

/* A stop signal cancels a pending SIGCONT and the other way round (POSIX 2.4.3). */
static void prepare_signal(linux_process_t *process, int signal) {
    if (stop_signal(signal)) {
        discard_everywhere(process, SIGNAL_BIT(SIGCONT));
    } else if (signal == SIGCONT) {
        discard_everywhere(process, STOP_SIGNALS);
        resume_group(process);
    }
}

static int thread_signal_queue(linux_thread_t *thread, int signal, const signal_information_t *information) {
    prepare_signal(thread->process, signal);
    if (signal_ignored(thread, signal)) return 0;
    int result = pending_add(&thread->pending, thread->process, signal, information);
    if (result < 0) return result;
    wake_for_signal(thread);
    signalfd_notify(thread->process, signal);
    return 0;
}

int signal_send_thread(linux_thread_t *thread, int signal, const signal_information_t *information) {
    process_lock_acquire();
    int result = thread_signal_queue(thread, signal, information);
    process_lock_release();
    return result;
}

/* The thread group leader (tid == pid) while it lives, else any live thread: Linux checks the leader's mask for kill(). */
static linux_thread_t *leader_of(linux_process_t *process) {
    linux_thread_t *any = NULL;
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        if (thread->state == THREAD_DEAD) continue;
        if (thread->tid == process->process->pid) return thread->linux_thread;
        if (!any) any = thread->linux_thread;
    }
    return any;
}

static int signal_wanted(const thread_t *thread, int signal) {
    uint64_t blocked = __atomic_load_n(&thread->linux_thread->blocked_signals, __ATOMIC_RELAXED);   /* rt_sigprocmask runs unlocked */
    return thread->state != THREAD_DEAD && !(blocked & SIGNAL_BIT(signal));
}

/* Linux complete_signal: the calling thread takes it on its way out, else a sleeping thread, else a running one. */
static thread_t *signal_receiver(linux_process_t *process, int signal) {
    thread_t *running = NULL;
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        if (!signal_wanted(thread, signal)) continue;
        if (thread == sched_current()) return NULL;
        if (thread->linux_thread->sleeping) return thread;
        if (!running) running = thread;
    }
    return running;
}

static int process_signal_queue(linux_process_t *process, int signal, const signal_information_t *information) {
    prepare_signal(process, signal);
    linux_thread_t *leader = leader_of(process);
    if (!leader || signal_ignored(leader, signal)) return 0;
    int result = pending_add(&process->shared_pending, process, signal, information);
    if (result < 0) return result;
    signalfd_notify(process, signal);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* pairs with shared_pending_retarget: the mask is read after the bit is set */
    thread_t *chosen = signal_receiver(process, signal);
    if (chosen) linux_thread_kick(chosen);
    return 0;
}

int signal_send_process(linux_process_t *process, int signal, const signal_information_t *information) {
    process_lock_acquire();
    int result = process_signal_queue(process, signal, information);
    process_lock_release();
    return result;
}

/* Linux force_sig_info_to_task: a fault signal that is blocked or ignored is unblocked and reset to SIG_DFL, so it kills. */
void signal_force(linux_thread_t *thread, int signal, const signal_information_t *information) {
    process_lock_acquire();
    struct kernel_sigaction *action = action_of(thread->process, signal);
    if ((thread->blocked_signals & SIGNAL_BIT(signal)) || action->sa_handler == SIG_IGN) {
        action->sa_handler = SIG_DFL;
        __atomic_and_fetch(&thread->blocked_signals, ~SIGNAL_BIT(signal), __ATOMIC_SEQ_CST);
    }
    if (action->sa_handler == SIG_DFL) thread->process->unkillable = 0;
    thread_signal_queue(thread, signal, information);
    process_lock_release();
}

/* Linux next_signal: CPU fault signals first, then the lowest number. */
static int next_signal(uint64_t candidates) {
    if (candidates & SYNCHRONOUS_SIGNALS) candidates &= SYNCHRONOUS_SIGNALS;
    return __builtin_ctzll(candidates) + 1;
}

int signal_dequeue(linux_thread_t *thread, uint64_t allowed, signal_information_t *information) {
    process_lock_acquire();
    uint64_t own = thread->pending.mask & allowed;
    signal_pending_t *source = own ? &thread->pending : &thread->process->shared_pending;
    uint64_t candidates = source->mask & allowed;
    int signal = candidates ? next_signal(candidates) : 0;
    if (signal) pending_take(source, signal, information);
    process_lock_release();
    return signal;
}

static int fault_signal(int signal) {
    return signal == SIGSEGV || signal == SIGBUS || signal == SIGILL || signal == SIGFPE || signal == SIGTRAP;
}

/* siginfo layouts as Linux picks them: fault address, child status, or sender plus si_value. */
static void fill_siginfo(siginfo_t *destination, int signal, const signal_information_t *information) {
    memory_set(destination, 0, sizeof(siginfo_t));
    destination->si_signo = signal;
    destination->si_code  = information->code;
    if (fault_signal(signal) && information->code > 0) {
        destination->fields.fault.si_addr = information->address;
        return;
    }
    destination->fields.queued.si_pid = information->sender_pid;
    destination->fields.queued.si_uid = information->sender_uid;
    if (signal == SIGCHLD && information->code > 0) destination->fields.child.si_status = information->status;
    else destination->fields.queued.si_value = information->value;
}

static int on_alternate_stack(const linux_thread_t *thread, uint64_t stack_pointer) {
    const stack_t *stack = &thread->alternate_stack;
    return !(stack->ss_flags & SS_DISABLE) &&
           stack_pointer > stack->ss_sp && stack_pointer <= stack->ss_sp + stack->ss_size;
}

/* The frame is built in kernel memory and copied out once, so a bad user stack ends in SIGSEGV, not a kernel fault. */
static int build_signal_frame(linux_thread_t *thread, trap_frame_t *frame, const signal_delivery_t *delivery, uint64_t frame_mask) {
    const struct kernel_sigaction *action = &delivery->action;
    const signal_information_t *information = &delivery->information;
    int signal = delivery->signal;
    uint64_t stack_pointer = frame->rsp;
    int was_on_alternate = on_alternate_stack(thread, stack_pointer);
    if ((action->sa_flags & SA_ONSTACK) && !(thread->alternate_stack.ss_flags & SS_DISABLE) && !was_on_alternate)
        stack_pointer = thread->alternate_stack.ss_sp + thread->alternate_stack.ss_size;
    else
        stack_pointer -= RED_ZONE_SIZE;

    uint64_t fpu_address = (stack_pointer - FXSAVE_SIZE) & ~(uint64_t)(FXSAVE_ALIGNMENT - 1);
    stack_pointer = fpu_address - sizeof(rt_signal_frame_t);
    stack_pointer = ((stack_pointer + 8) & ~15ULL) - 8;   /* ABI: (rsp + 8) is 16-byte aligned at function entry */

    uint8_t fpu_state[FXSAVE_SIZE] __attribute__((aligned(FXSAVE_ALIGNMENT)));
    __asm__ volatile ("fxsave (%0)" :: "r"(fpu_state) : "memory");
    rt_signal_frame_t signal_frame;
    memory_set(&signal_frame, 0, sizeof(signal_frame));
    signal_frame.return_address = action->sa_restorer;
    struct ucontext *context = &signal_frame.context;
    context->uc_stack.ss_sp    = thread->alternate_stack.ss_sp;
    context->uc_stack.ss_size  = thread->alternate_stack.ss_size;
    context->uc_stack.ss_flags = thread->alternate_stack.ss_flags | (was_on_alternate ? SS_ONSTACK : 0);
    struct sigcontext *registers = &context->uc_mcontext;
    registers->r8  = frame->r8;  registers->r9  = frame->r9;  registers->r10 = frame->r10;
    registers->r11 = frame->r11; registers->r12 = frame->r12; registers->r13 = frame->r13;
    registers->r14 = frame->r14; registers->r15 = frame->r15;
    registers->rdi = frame->rdi; registers->rsi = frame->rsi; registers->rbp = frame->rbp;
    registers->rbx = frame->rbx; registers->rdx = frame->rdx; registers->rax = frame->rax;
    registers->rcx = frame->rcx; registers->rsp = frame->rsp; registers->rip = frame->rip;
    registers->eflags  = frame->rflags;
    registers->cs      = GDT_USER_CS | 3;
    registers->ss      = GDT_USER_SS | 3;
    registers->err     = frame->error_code;
    registers->trapno  = frame->vector;
    registers->oldmask = frame_mask;
    registers->cr2     = information->address;
    registers->fpstate = fpu_address;
    context->uc_sigmask = frame_mask;
    fill_siginfo(&signal_frame.information, signal, information);
    if (copy_to_user(fpu_address, fpu_state, FXSAVE_SIZE) < 0 ||
        copy_to_user(stack_pointer, &signal_frame, sizeof(signal_frame)) < 0) return -EFAULT;

    frame->rsp = stack_pointer;
    frame->rip = action->sa_handler;
    frame->rdi = (uint64_t)signal;
    frame->rsi = stack_pointer + offsetof(rt_signal_frame_t, information);
    frame->rdx = stack_pointer + offsetof(rt_signal_frame_t, context);
    frame->rax = 0;
    frame->rflags &= ~(uint64_t)(RFLAGS_TRAP | RFLAGS_DIRECTION);
    return 0;
}

static void restart_syscall(trap_frame_t *frame) {
    frame->rax = frame->vector;
    frame->rip -= SYSCALL_INSTRUCTION_LENGTH;
}

static void report_fatal_signal(linux_process_t *process, int signal) {
    serial_puts("[linux] pid ");
    serial_put_hex((uint64_t)linux_pid(process), 4);
    serial_puts(" killed by signal ");
    serial_put_hex((uint64_t)signal, 2);
    serial_puts("\n");
}

#define RESTART_NONE            0
#define RESTART_WITH_SA_RESTART 1   /* -ERESTARTSYS */
#define RESTART_ALWAYS          2   /* -ERESTARTNOINTR: restarted even without SA_RESTART */
#define RESTART_AFTER_STOP      3   /* -EINTR: restarted only when the thread waited in a group stop meanwhile */

/* POSIX: no member has a parent in another process group of the same session. */
static int group_orphaned(int32_t group, int32_t session) {
    for (linux_process_t *member = linux_process_table(); member; member = member->next_in_table) {
        if (member->zombie || member->process_group != group) continue;
        const linux_process_t *parent = member->parent;
        if (parent && parent->process_group != group && parent->session == session) return 0;
    }
    return 1;
}

/* Default action of a stop signal: the whole process stops, and every thread waits for SIGCONT or a fatal signal. */
static void group_stop(linux_process_t *process, int signal) {
    if (process->stopped) return;
    process->stopped = 1;
    process->stop_signal = signal;
    process->stop_unreported = 1;
    process->continue_unreported = 0;
    stopped_process_count++;
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next)
        if (thread->state != THREAD_DEAD) linux_thread_kick(thread);
    report_job_control(process, CLD_STOPPED, signal);
}

static int group_stop_over(void *process) { return !__atomic_load_n(&((linux_process_t *)process)->stopped, __ATOMIC_ACQUIRE); }

/* Returns 1 when the thread had to wait; a lock-free SIGCONT may end the stop at any time, so the check runs once queued. */
static int wait_while_group_stopped(linux_thread_t *thread) {
    linux_process_t *process = thread->process;
    int waited = 0;
    while (!group_stop_over(process) && !signal_fatal_pending(thread)) {
        linux_wait_queue_sleep_killable(&process->stop_waiters, group_stop_over, process);
        waited = 1;
    }
    return waited;
}

/* The group is in a stop-able state and the signal may stop it: TSTP, TTIN and TTOU never stop an orphaned group. */
static void default_stop(linux_process_t *process, int signal) {
    if (process->unkillable) return;
    if (signal != SIGSTOP && group_orphaned(process->process_group, process->session)) return;
    group_stop(process, signal);
}

typedef enum { OUTCOME_NONE, OUTCOME_STOPPED, OUTCOME_FATAL, OUTCOME_HANDLER } signal_outcome_t;

/* Linux get_signal: dequeues until a signal stops the group, kills it or has a handler; the process lock is held. */
static signal_outcome_t signal_get(linux_thread_t *thread, signal_delivery_t *delivery) {
    linux_process_t *process = thread->process;
    for (;;) {
        int signal = signal_dequeue(thread, ~(thread->blocked_signals & ~UNBLOCKABLE_SIGNALS), &delivery->information);
        if (!signal) return OUTCOME_NONE;
        delivery->signal = signal;
        struct kernel_sigaction *action = action_of(process, signal);
        if (action->sa_handler == SIG_IGN) continue;
        if (action->sa_handler != SIG_DFL) {
            delivery->action = *action;
            if (action->sa_flags & SA_RESETHAND) action->sa_handler = SIG_DFL;
            return OUTCOME_HANDLER;
        }
        if (stop_signal(signal)) { default_stop(process, signal); return OUTCOME_STOPPED; }
        if (!default_ignored(signal) && !process->unkillable) return OUTCOME_FATAL;
    }
}

/* -EINTR or a restart for the interrupted syscall, as the handler's SA_RESTART says; returns the new restart state. */
static int syscall_restart_apply(trap_frame_t *frame, int from_syscall, const struct kernel_sigaction *action) {
    if (from_syscall == RESTART_NONE || from_syscall == RESTART_AFTER_STOP) return RESTART_NONE;
    if ((action->sa_flags & SA_RESTART) || from_syscall == RESTART_ALWAYS) restart_syscall(frame);
    else frame->rax = (uint64_t)-EINTR;
    return RESTART_NONE;
}

/* Builds the handler's frame and blocks its sa_mask, and the signal itself unless SA_NODEFER. */
static void handler_enter(linux_thread_t *thread, trap_frame_t *frame, const signal_delivery_t *delivery) {
    uint64_t frame_mask = thread->restore_saved_mask ? thread->saved_blocked_signals : thread->blocked_signals;
    thread->restore_saved_mask = 0;
    if (build_signal_frame(thread, frame, delivery, frame_mask) < 0) {
        report_fatal_signal(thread->process, SIGSEGV);
        linux_group_exit(WAIT_STATUS_SIGNALED(SIGSEGV) | WAIT_STATUS_CORE);
    }
    uint64_t blocked = thread->blocked_signals | delivery->action.sa_mask;
    if (!(delivery->action.sa_flags & SA_NODEFER)) blocked |= SIGNAL_BIT(delivery->signal);
    signal_mask_set(thread, blocked);
}

/* Group stops wait, exits and the user copy of the frame all run outside the process lock. */
static void deliver_signals(linux_thread_t *thread, trap_frame_t *frame, int from_syscall) {
    linux_process_t *process = thread->process;
    int stopped_here = 0;
    for (;;) {
        if (thread->killed || process->group_exiting) linux_thread_exit(process->group_exit_status);
        stopped_here |= wait_while_group_stopped(thread);
        if (thread->killed || process->group_exiting) linux_thread_exit(process->group_exit_status);
        signal_delivery_t delivery;
        process_lock_acquire();
        signal_outcome_t outcome = signal_get(thread, &delivery);
        process_lock_release();
        if (outcome == OUTCOME_STOPPED) continue;
        if (outcome == OUTCOME_NONE) break;
        if (outcome == OUTCOME_FATAL) {
            report_fatal_signal(process, delivery.signal);
            linux_group_exit(WAIT_STATUS_SIGNALED(delivery.signal) | (default_dumps_core(delivery.signal) ? WAIT_STATUS_CORE : 0));
        }
        from_syscall = syscall_restart_apply(frame, from_syscall, &delivery.action);
        handler_enter(thread, frame, &delivery);
        break;
    }
    if (from_syscall == RESTART_AFTER_STOP) from_syscall = stopped_here ? RESTART_ALWAYS : RESTART_NONE;
    if (from_syscall) restart_syscall(frame);
    if (thread->restore_saved_mask) {
        signal_mask_set(thread, thread->saved_blocked_signals);
        thread->restore_saved_mask = 0;
    }
}

/* Linux check_process_timers: the hard limit kills, the soft limit raises SIGXCPU and moves itself one second on. */
static void cpu_limit_enforce(linux_thread_t *thread) {
    linux_process_t *process = thread->process;
    if (__atomic_load_n(&process->resource_limits[RLIMIT_CPU].rlim_cur, __ATOMIC_RELAXED) == RLIM_INFINITY) return;
    signal_information_t information = { .code = SI_KERNEL };
    process_lock_acquire();   /* threads returning at once move the soft limit on only once */
    int state = accounting_cpu_limit_state(process);
    if (state == CPU_LIMIT_SOFT) process->resource_limits[RLIMIT_CPU].rlim_cur++;
    if (state != CPU_LIMIT_NONE) signal_send_process(process, state == CPU_LIMIT_HARD ? SIGKILL : SIGXCPU, &information);
    process_lock_release();
}

/* Runs on every return to user mode without the kernel lock: group exit, signal handlers, syscall restart, register check. */
static void return_to_user(trap_frame_t *frame, int from_syscall) {
    linux_thread_t *thread = linux_current_thread();
    if (!thread) return;
    cpu_limit_enforce(thread);
    if (io_uring_task_work_pending(thread->process)) {
        kernel_lock_acquire();   /* io_uring requests still run under the kernel lock; the return to user mode drops it */
        io_uring_task_run(thread->process);
    }
    for (;;) {
        cgroup_freeze_park(thread);
        deliver_signals(thread, frame, from_syscall);
        if (user_register_state_valid(frame)) {
            accounting_user_return(thread);
            return;
        }
        from_syscall = RESTART_NONE;
        signal_information_t information = { .code = SI_KERNEL };
        signal_force(thread, SIGSEGV, &information);
    }
}

void linux_return_to_user(trap_frame_t *frame) { return_to_user(frame, RESTART_NONE); }

int linux_return_work_pending(linux_thread_t *thread, const trap_frame_t *frame) {
    linux_process_t *process = thread->process;
    return signal_fatal_pending(thread) || signal_deliverable(thread) || thread->restore_saved_mask ||
           io_uring_task_work_pending(process) || process->resource_limits[RLIMIT_CPU].rlim_cur != RLIM_INFINITY ||
           !user_register_state_valid(frame);
}

void linux_return_from_syscall(trap_frame_t *frame) {
    int restart = RESTART_NONE;
    if (frame->vector != SYSCALL_NUMBER_NONE && frame->rax == (uint64_t)-ERESTARTSYS) restart = RESTART_WITH_SA_RESTART;
    if (frame->vector != SYSCALL_NUMBER_NONE && frame->rax == (uint64_t)-ERESTARTNOINTR) restart = RESTART_ALWAYS;
    if (frame->vector != SYSCALL_NUMBER_NONE && frame->rax == (uint64_t)-EINTR) restart = RESTART_AFTER_STOP;
    return_to_user(frame, restart);
}

/* ── CPU exceptions → signals ────────────────────────────────────────── */

static int exception_signal(uint64_t vector, int32_t *code) {
    switch (vector) {
    case EXCEPTION_DIVIDE:         *code = FPE_INTDIV; return SIGFPE;
    case EXCEPTION_X87:
    case EXCEPTION_SIMD:           *code = SI_KERNEL;  return SIGFPE;
    case EXCEPTION_INVALID_OPCODE: *code = ILL_ILLOPN; return SIGILL;
    case EXCEPTION_DEBUG:
    case EXCEPTION_BREAKPOINT:     *code = SI_KERNEL;  return SIGTRAP;
    case EXCEPTION_ALIGNMENT:      *code = SI_KERNEL;  return SIGBUS;
    default:                       *code = SI_KERNEL;  return SIGSEGV;
    }
}

static page_fault_t page_fault_of(const trap_frame_t *frame, uint64_t address, int no_wait) {
    return (page_fault_t){ .address = address, .write = (frame->error_code & PAGE_FAULT_WRITE) != 0,
                           .instruction_fetch = (frame->error_code & PAGE_FAULT_INSTRUCTION) != 0,
                           .no_wait = (uint8_t)no_wait };
}

/* A kernel-mode page fault on user memory: demand paging or copy-on-write for the user-copy helpers. Anything else
   returns 0, so exception_dispatch takes the helper's fixup (-EFAULT) or halts on a kernel bug. */
static int kernel_fault_allowed(const linux_thread_t *thread, const trap_frame_t *frame, uint64_t address) {
    if (frame->vector != EXCEPTION_PAGE_FAULT || address >= USER_SPACE_END || !thread->process->address_space) return 0;
    if (frame->error_code & PAGE_FAULT_INSTRUCTION) return 0;                             /* SMEP */
    return !user_access_smap_enabled || (frame->rflags & RFLAGS_ALIGNMENT_CHECK) != 0;   /* SMAP: only inside the helpers */
}

/* The shared path first; else the kernel lock, which a lock-free system call does not hold yet. With interrupts off
   the fault must not sleep, so without the kernel lock it fails like Linux's pagefault_disable (docs/kernel/memory.md). */
static int kernel_fault_on_user_memory(linux_thread_t *thread, const trap_frame_t *frame, uint64_t address) {
    int interrupts_on = (frame->rflags & RFLAGS_INTERRUPT_ENABLE) != 0;
    if (interrupts_on) interrupts_restore(RFLAGS_INTERRUPT_ENABLE);
    if (!kernel_fault_allowed(thread, frame, address)) return 0;
    int take_lock = !kernel_lock_held();
    if (take_lock && !interrupts_on) return 0;   /* Linux pagefault_disable: futex reads under a bucket lock */
    address_space_t *space = thread->process->address_space;
    page_fault_t fault = page_fault_of(frame, address, !interrupts_on);
    if (address_space_fault_shared(space, &fault)) {
        accounting_fault(thread, 0);
        return 1;
    }
    if (take_lock) kernel_lock_acquire();
    uint64_t swap_ins = space->swap_in_count;
    int resolved = address_space_handle_fault(space, &fault) == 0;
    if (resolved) accounting_fault(thread, space->swap_in_count - swap_ins);
    if (take_lock) kernel_lock_release_all();
    return resolved;
}

/* Most user page faults (anonymous memory, copy-on-write) end here, with no kernel lock and other CPUs faulting at once. */
static int user_fault_shared(linux_thread_t *thread, const trap_frame_t *frame, uint64_t address) {
    address_space_t *space = thread->process->address_space;
    page_fault_t fault = page_fault_of(frame, address, 0);
    if (!space || address >= USER_SPACE_END || !address_space_fault_shared(space, &fault)) return 0;
    accounting_fault(thread, 0);
    accounting_user_return(thread);
    return 1;
}

static int handle_exception(trap_frame_t *frame, uint64_t fault_address) {
    linux_thread_t *thread = linux_current_thread();
    // NT and Mach have no signals or exception ports: exception_dispatch ends their process (SEC-4).
    if (!thread) return 0;
    if (!TRAP_FRAME_USER_MODE(frame)) return kernel_fault_on_user_memory(thread, frame, fault_address);
    signal_information_t information = { 0 };
    int signal;
    if (frame->vector == EXCEPTION_PAGE_FAULT) {
        linux_process_t *process = thread->process;
        uint64_t swap_ins = process->address_space ? process->address_space->swap_in_count : 0;
        page_fault_t fault = page_fault_of(frame, fault_address, 0);
        int result = process->address_space && fault_address < USER_SPACE_END
            ? address_space_handle_fault(process->address_space, &fault) : SEGV_MAPERR;
        if (result == 0) {
            accounting_fault(thread, process->address_space->swap_in_count - swap_ins);
            accounting_user_return(thread);
            return 1;
        }
        if (signal_fatal_pending(thread)) {   /* the OOM killer's victim: die by SIGKILL, not by the failed fault */
            linux_return_to_user(frame);
            return 1;
        }
        signal = SIGSEGV;
        information.code = result;
        information.address = fault_address;
    } else {
        if (frame->vector == EXCEPTION_GENERAL_PROTECTION && umip_emulate(frame)) {
            linux_return_to_user(frame);
            return 1;
        }
        signal = exception_signal(frame->vector, &information.code);
        information.address = frame->rip;
        if (frame->vector == EXCEPTION_GENERAL_PROTECTION) information.address = 0;
    }
    signal_force(thread, signal, &information);
    linux_return_to_user(frame);
    return 1;
}

/* A user-mode exception is kernel time of its thread from here to the return; only a page fault the shared path
   cannot resolve takes the kernel lock (docs/kernel/scheduler.md, "Removing the kernel lock"). */
static int linux_exception_hook(trap_frame_t *frame, uint64_t fault_address) {
    linux_thread_t *thread = linux_current_thread();
    int user_mode = TRAP_FRAME_USER_MODE(frame);
    if (thread && user_mode) accounting_kernel_enter(thread);
    if (user_mode) interrupts_restore(RFLAGS_INTERRUPT_ENABLE);   /* user mode runs with interrupts on; TLB shootdowns need them */
    if (user_mode && frame->vector == EXCEPTION_PAGE_FAULT) {
        if (thread && user_fault_shared(thread, frame, fault_address)) return 1;
        kernel_lock_acquire();
    }
    return handle_exception(frame, fault_address);
}

void linux_signal_initialize(void) { idt_set_exception_hook(linux_exception_hook); }

/* ── Syscalls ────────────────────────────────────────────────────────── */

/* Linux do_sigaction: a handler that ignores the signal drops what is pending of it everywhere in the process. */
static void action_install(linux_process_t *process, int signal, const struct kernel_sigaction *requested) {
    struct kernel_sigaction *action = action_of(process, signal);
    *action = *requested;
    action->sa_mask &= ~UNBLOCKABLE_SIGNALS;
    if (handler_ignores(process, signal)) discard_everywhere(process, SIGNAL_BIT(signal));
}

/* Without the kernel lock: the user copies run before and after the process lock. */
static int64_t sys_rt_sigaction(uint64_t signal, uint64_t new_action, uint64_t old_action, uint64_t set_size) {
    if (set_size != sizeof(uint64_t) || !signal_valid(signal)) return -EINVAL;
    if (new_action && (signal == SIGKILL || signal == SIGSTOP)) return -EINVAL;
    struct kernel_sigaction requested, previous;
    if (new_action && copy_from_user(&requested, new_action, sizeof(requested)) < 0) return -EFAULT;
    linux_process_t *process = linux_current_process();
    process_lock_acquire();
    previous = *action_of(process, (int)signal);
    if (new_action) action_install(process, (int)signal, &requested);
    process_lock_release();
    if (old_action && copy_to_user(old_action, &previous, sizeof(previous)) < 0) return -EFAULT;
    return 0;
}

/* Linux retarget_shared_pending: a process-wide signal this thread blocks from now on goes to a thread that takes it. */
static void shared_pending_retarget(linux_thread_t *thread, uint64_t newly_blocked) {
    uint64_t waiting = __atomic_load_n(&thread->process->shared_pending.mask, __ATOMIC_SEQ_CST) & newly_blocked;
    if (!waiting) return;
    process_lock_acquire();
    for (; waiting; waiting &= waiting - 1) {
        thread_t *chosen = signal_receiver(thread->process, __builtin_ctzll(waiting) + 1);
        if (chosen) linux_thread_kick(chosen);
    }
    process_lock_release();
}

/* Only the thread itself writes its mask; senders read it atomically, so no lock is needed here. */
void signal_mask_set(linux_thread_t *thread, uint64_t mask) {
    uint64_t previous = thread->blocked_signals;
    mask &= ~UNBLOCKABLE_SIGNALS;
    __atomic_store_n(&thread->blocked_signals, mask, __ATOMIC_SEQ_CST);
    shared_pending_retarget(thread, mask & ~previous);
}

static int mask_change(uint64_t how, uint64_t set, uint64_t previous, uint64_t *changed) {
    switch (how) {
    case SIG_BLOCK:   *changed = previous | set; break;
    case SIG_UNBLOCK: *changed = previous & ~set; break;
    case SIG_SETMASK: *changed = set; break;
    default: return -EINVAL;
    }
    *changed &= ~UNBLOCKABLE_SIGNALS;
    return 0;
}

static int64_t sys_rt_sigprocmask(uint64_t how, uint64_t new_set, uint64_t old_set, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    linux_thread_t *thread = linux_current_thread();
    uint64_t set = 0, previous = thread->blocked_signals, changed;
    if (new_set) {
        if (get_user(set, new_set) < 0) return -EFAULT;
        if (mask_change(how, set, previous, &changed) < 0) return -EINVAL;
        signal_mask_set(thread, changed);
    }
    return old_set ? put_user(previous, old_set) : 0;
}

static int64_t sys_rt_sigpending(uint64_t set, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    linux_thread_t *thread = linux_current_thread();
    uint64_t pending = __atomic_load_n(&thread->pending.mask, __ATOMIC_RELAXED) |
                       __atomic_load_n(&thread->process->shared_pending.mask, __ATOMIC_RELAXED);
    return put_user(pending & thread->blocked_signals, set);
}

static int64_t sys_rt_sigreturn(void) {
    trap_frame_t *frame = linux_current_frame();
    linux_thread_t *thread = linux_current_thread();
    struct ucontext context;
    if (copy_from_user(&context, frame->rsp, sizeof(context)) < 0) {
        report_fatal_signal(thread->process, SIGSEGV);
        linux_group_exit(WAIT_STATUS_SIGNALED(SIGSEGV));
    }
    const struct sigcontext *registers = &context.uc_mcontext;
    uint8_t fpu_state[FXSAVE_SIZE] __attribute__((aligned(FXSAVE_ALIGNMENT)));
    int fpu_restore = registers->fpstate && copy_from_user(fpu_state, registers->fpstate, FXSAVE_SIZE) == 0;
    frame->r8  = registers->r8;  frame->r9  = registers->r9;  frame->r10 = registers->r10;
    frame->r11 = registers->r11; frame->r12 = registers->r12; frame->r13 = registers->r13;
    frame->r14 = registers->r14; frame->r15 = registers->r15;
    frame->rdi = registers->rdi; frame->rsi = registers->rsi; frame->rbp = registers->rbp;
    frame->rbx = registers->rbx; frame->rdx = registers->rdx; frame->rax = registers->rax;
    frame->rcx = registers->rcx; frame->rsp = registers->rsp; frame->rip = registers->rip;
    frame->rflags = (registers->eflags & USER_RFLAGS_MASK) | RFLAGS_DEFAULT;
    frame->cs = GDT_USER_CS | 3;
    frame->ss = GDT_USER_SS | 3;
    frame->vector = SYSCALL_NUMBER_NONE;
    if (fpu_restore) {
        *(uint32_t *)(fpu_state + FXSAVE_MXCSR_OFFSET) &= MXCSR_VALID_BITS;
        __asm__ volatile ("fxrstor (%0)" :: "r"(fpu_state) : "memory");
    }
    signal_mask_set(thread, context.uc_sigmask);
    return (int64_t)frame->rax;
}

static int64_t sys_rt_sigsuspend(uint64_t mask, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    uint64_t requested;
    if (get_user(requested, mask) < 0) return -EFAULT;
    linux_thread_t *thread = linux_current_thread();
    thread->saved_blocked_signals = thread->blocked_signals;
    thread->restore_saved_mask    = 1;
    signal_mask_set(thread, requested);
    while (linux_sleep(0) != WAIT_INTERRUPTED) { }
    return -EINTR;
}

static int64_t sys_pause(void) {
    while (linux_sleep(0) != WAIT_INTERRUPTED) { }
    return -EINTR;
}

/* Linux real_blocked: the waited-for signals are unblocked for the wait, and the old mask keeps them from being ignored. */
static int64_t end_timed_wait(linux_thread_t *thread, int64_t result) {
    signal_mask_set(thread, thread->real_blocked_signals);
    __atomic_store_n(&thread->real_blocked_signals, 0, __ATOMIC_RELEASE);
    return result;
}

static int64_t wait_for_signal(linux_thread_t *thread, uint64_t set, uint64_t deadline_tick, uint64_t information_address) {
    for (;;) {
        signal_information_t information;
        int signal = signal_dequeue(thread, set, &information);
        if (!signal) {
            int result = linux_sleep(deadline_tick);
            if (result == WAIT_TIMED_OUT) return -EAGAIN;
            if (result == WAIT_INTERRUPTED && !((thread->pending.mask | thread->process->shared_pending.mask) & set)) return -EINTR;
            continue;
        }
        if (!information_address) return signal;
        siginfo_t user_information;
        fill_siginfo(&user_information, signal, &information);
        return copy_to_user(information_address, &user_information, sizeof(user_information)) < 0 ? -EFAULT : signal;
    }
}

static int64_t sys_rt_sigtimedwait(uint64_t set_address, uint64_t information_address,
                                   uint64_t timeout_address, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    uint64_t set;
    if (get_user(set, set_address) < 0) return -EFAULT;
    set &= ~UNBLOCKABLE_SIGNALS;
    uint64_t deadline_tick = 0;
    if (timeout_address) {
        struct timespec timeout;
        if (copy_from_user(&timeout, timeout_address, sizeof(timeout)) < 0) return -EFAULT;
        if (!linux_timespec_valid(&timeout)) return -EINVAL;
        deadline_tick = linux_deadline_from_timespec(&timeout, CLOCK_MONOTONIC, 0);
    }
    linux_thread_t *thread = linux_current_thread();
    __atomic_store_n(&thread->real_blocked_signals, thread->blocked_signals, __ATOMIC_RELEASE);
    signal_mask_set(thread, thread->blocked_signals & ~set);
    return end_timed_wait(thread, wait_for_signal(thread, set, deadline_tick, information_address));
}

static int64_t sys_sigaltstack(uint64_t new_stack, uint64_t old_stack) {
    linux_thread_t *thread = linux_current_thread();
    trap_frame_t *frame = linux_current_frame();
    stack_t requested, previous = thread->alternate_stack;
    if (on_alternate_stack(thread, frame->rsp)) previous.ss_flags |= SS_ONSTACK;
    if (new_stack) {
        if (copy_from_user(&requested, new_stack, sizeof(requested)) < 0) return -EFAULT;
        if (on_alternate_stack(thread, frame->rsp)) return -EPERM;
        if (requested.ss_flags & ~SS_DISABLE) return -EINVAL;
        if (!(requested.ss_flags & SS_DISABLE) && requested.ss_size < MINSIGSTKSZ) return -ENOMEM;
        thread->alternate_stack = requested;
    }
    return old_stack ? copy_to_user(old_stack, &previous, sizeof(previous)) : 0;
}

static signal_information_t user_signal_information(void) {
    linux_process_t *process = linux_current_process();
    signal_information_t information = { .code = SI_USER, .sender_pid = linux_pid(process), .sender_uid = current_credentials()->uid };
    return information;
}

/* Linux check_kill_permission: the caller's own thread group, kill_ok_by_cred, or SIGCONT within the session. */
static int kill_permitted(linux_process_t *target, int signal) {
    linux_process_t *self = linux_current_process();
    if (target == self || linux_may_signal(target)) return 1;
    return signal == SIGCONT && target->session == self->session;
}

static int64_t send_user_signal(linux_process_t *target, int signal, const signal_information_t *information) {
    if (!kill_permitted(target, signal)) return -EPERM;
    return signal ? process_signal_queue(target, signal, information) : 0;
}

/* kill(-1): every process but init and the caller; refusals count as sent, like Linux. */
static int64_t kill_everyone(int signal, const signal_information_t *information) {
    linux_process_t *self = linux_current_process();
    int count = 0;
    int64_t result = 0;
    for (linux_process_t *target = linux_process_table(); target; target = target->next_in_table) {
        if (target->zombie || target == self || target == linux_init_process()) continue;
        count++;
        int64_t error = send_user_signal(target, signal, information);
        if (error != -EPERM) result = error;
    }
    return count ? result : -ESRCH;
}

/* A process group succeeds if one member got the signal, else fails with the last error (Linux __kill_pgrp_info). */
static int64_t kill_group(int32_t group, int signal, const signal_information_t *information) {
    int delivered = 0;
    int64_t result = -ESRCH;
    for (linux_process_t *target = linux_process_table(); target; target = target->next_in_table) {
        if (target->zombie || target->process_group != group) continue;
        result = send_user_signal(target, signal, information);
        delivered |= result == 0;
    }
    return delivered ? 0 : result;
}

static int64_t kill_target(int32_t pid, int signal, const signal_information_t *information) {
    if (pid > 0) {
        linux_process_t *target = linux_process_find(pid);
        return target ? send_user_signal(target, signal, information) : -ESRCH;
    }
    if (pid == -1) return kill_everyone(signal, information);
    return kill_group(pid == 0 ? linux_current_process()->process_group : -pid, signal, information);
}

/* Without the kernel lock: the lookup and the send share one hold of the process lock, so the target cannot be freed between. */
static int64_t sys_kill(int32_t pid, int32_t signal) {
    if (signal && !signal_valid(signal)) return -EINVAL;
    if (pid == INT32_MIN) return -ESRCH;
    signal_information_t information = user_signal_information();
    process_lock_acquire();
    int64_t result = kill_target(pid, signal, &information);
    process_lock_release();
    return result;
}

/* The group has stopped members and became orphaned: POSIX sends its members SIGHUP, then SIGCONT. */
static void orphaned_group_hangup(int32_t group, int32_t session) {
    if (!stopped_process_count || !group_orphaned(group, session)) return;
    int has_stopped_member = 0;
    for (linux_process_t *member = linux_process_table(); member; member = member->next_in_table)
        has_stopped_member |= !member->zombie && member->process_group == group && member->stopped;
    if (!has_stopped_member) return;
    signal_information_t information = { .code = SI_KERNEL };
    for (linux_process_t *member = linux_process_table(); member; member = member->next_in_table) {
        if (member->zombie || member->process_group != group) continue;
        signal_send_process(member, SIGHUP, &information);
        signal_send_process(member, SIGCONT, &information);
    }
}

void signal_process_exited(linux_process_t *process, linux_process_t *first_orphan, int orphan_count) {
    process_lock_acquire();
    if (process->stopped) {
        process->stopped = 0;
        stopped_process_count--;
    }
    orphaned_group_hangup(process->process_group, process->session);
    for (linux_process_t *child = first_orphan; orphan_count > 0 && child; child = child->next_sibling, orphan_count--)
        orphaned_group_hangup(child->process_group, child->session);
    process_lock_release();
}

void signal_send_group(int32_t group, int signal) {
    signal_information_t information = { .code = SI_KERNEL };
    process_lock_acquire();
    for (linux_process_t *member = linux_process_table(); member; member = member->next_in_table)
        if (!member->zombie && member->process_group == group) process_signal_queue(member, signal, &information);
    process_lock_release();
}

int signal_group_orphaned(int32_t group, int32_t session) {
    process_lock_acquire();
    int orphaned = group_orphaned(group, session);
    process_lock_release();
    return orphaned;
}

int signal_blocked_or_ignored(const linux_thread_t *thread, int signal) {
    process_lock_acquire();
    int result = (thread->blocked_signals & SIGNAL_BIT(signal)) || action_of(thread->process, signal)->sa_handler == SIG_IGN;
    process_lock_release();
    return result;
}

void signal_send_all_processes(int signal) {
    signal_information_t information = { .code = SI_KERNEL };
    process_lock_acquire();
    for (linux_process_t *target = linux_process_table(); target; target = target->next_in_table)
        if (!target->zombie) process_signal_queue(target, signal, &information);
    process_lock_release();
}

static int64_t thread_target_send(int64_t group, int64_t tid, uint64_t signal, const signal_information_t *information) {
    linux_thread_t *target = linux_thread_find((int32_t)tid);
    if (!target || (group > 0 && linux_pid(target->process) != group)) return -ESRCH;
    if (!kill_permitted(target->process, (int)signal)) return -EPERM;
    return signal ? thread_signal_queue(target, (int)signal, information) : 0;
}

static int64_t send_to_thread(int64_t group, int64_t tid, uint64_t signal, const signal_information_t *information) {
    if (tid <= 0 || (signal && !signal_valid(signal))) return -EINVAL;
    process_lock_acquire();
    int64_t result = thread_target_send(group, tid, signal, information);
    process_lock_release();
    return result;
}

static signal_information_t thread_kill_information(void) {
    signal_information_t information = user_signal_information();
    information.code = SI_TKILL;
    return information;
}

static int64_t sys_tkill(int32_t tid, int32_t signal) {
    signal_information_t information = thread_kill_information();
    return send_to_thread(0, tid, signal, &information);
}

static int64_t sys_tgkill(int32_t group, int32_t tid, int32_t signal) {
    if (group <= 0) return -EINVAL;
    signal_information_t information = thread_kill_information();
    return send_to_thread(group, tid, signal, &information);
}

/* Linux __copy_siginfo_from_user: the caller's code, pid, uid and value travel with the signal. */
static int copy_queued_information(uint64_t address, signal_information_t *information) {
    siginfo_t source;
    if (copy_from_user(&source, address, sizeof(source)) < 0) return -EFAULT;
    *information = (signal_information_t){ .code = source.si_code, .sender_pid = source.fields.queued.si_pid,
                                           .sender_uid = source.fields.queued.si_uid, .value = source.fields.queued.si_value };
    return 0;
}

/* Nobody may pretend to be the kernel or kill()/tgkill() towards another task (Linux do_rt_sigqueueinfo). */
static int impersonates_kernel(const signal_information_t *information) {
    return information->code >= 0 || information->code == SI_TKILL;
}

static int64_t sys_rt_sigqueueinfo(int32_t pid, int32_t signal, uint64_t information_address) {
    signal_information_t information;
    int result = copy_queued_information(information_address, &information);
    if (result < 0) return result;
    if (impersonates_kernel(&information) && pid != linux_pid(linux_current_process())) return -EPERM;
    process_lock_acquire();
    linux_process_t *target = linux_process_find((int32_t)pid);
    int64_t sent = !target ? -ESRCH : signal && !signal_valid(signal) ? -EINVAL : send_user_signal(target, signal, &information);
    process_lock_release();
    return sent;
}

static int64_t sys_rt_tgsigqueueinfo(int32_t group, int32_t tid, int32_t signal, uint64_t information_address) {
    signal_information_t information;
    int result = copy_queued_information(information_address, &information);
    if (result < 0) return result;
    if (group <= 0 || tid <= 0) return -EINVAL;
    if (impersonates_kernel(&information) && tid != (int64_t)sched_current()->tid) return -EPERM;
    return send_to_thread(group, tid, signal, &information);
}

void linux_register_signal_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 13,  sys_rt_sigaction);
    SYSCALL(table, 14,  sys_rt_sigprocmask);
    SYSCALL(table, 15,  sys_rt_sigreturn);
    SYSCALL(table, 34,  sys_pause);
    SYSCALL(table, 62,  sys_kill);
    SYSCALL(table, 127, sys_rt_sigpending);
    SYSCALL(table, 128, sys_rt_sigtimedwait);
    SYSCALL(table, 129, sys_rt_sigqueueinfo);
    SYSCALL(table, 130, sys_rt_sigsuspend);
    SYSCALL(table, 131, sys_sigaltstack);
    SYSCALL(table, 200, sys_tkill);
    SYSCALL(table, 234, sys_tgkill);
    SYSCALL(table, 297, sys_rt_tgsigqueueinfo);
}
