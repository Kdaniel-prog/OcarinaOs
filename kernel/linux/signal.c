#include "task.h"
#include "cpu/idt.h"
#include "cpu/gdt.h"
#include "platform/serial.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/mm/heap.h"
#include <stddef.h>

/* Signal delivery follows arch/x86/kernel/signal.c: see docs/linux-abi.md ("Signals"). */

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
#define NULL_PAGE_END        4096       /* never mapped: a kernel access below it is a NULL dereference */
#define RFLAGS_TRAP          0x100
#define RFLAGS_DIRECTION     0x400
#define SYSCALL_INSTRUCTION_LENGTH 2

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

typedef struct rt_signal_frame {
    uint64_t        return_address;   /* sa_restorer, popped by the handler's RET */
    struct ucontext context;
    siginfo_t       information;
} rt_signal_frame_t;

static int signal_valid(uint64_t signal) { return signal >= 1 && signal <= LINUX_SIGNAL_COUNT; }

static int default_ignored(int signal) {
    return signal == SIGCHLD || signal == SIGURG || signal == SIGWINCH || signal == SIGCONT ||
           signal == SIGSTOP || signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU;
}

static int default_dumps_core(int signal) {
    return signal == SIGQUIT || signal == SIGILL || signal == SIGTRAP || signal == SIGABRT ||
           signal == SIGBUS || signal == SIGFPE || signal == SIGSEGV || signal == SIGXCPU ||
           signal == SIGXFSZ || signal == SIGSYS;
}

static struct kernel_sigaction *action_of(linux_process_t *process, int signal) {
    return &process->signal_handlers->actions[signal - 1];
}

static int signal_ignored(linux_process_t *process, int signal) {
    uint64_t handler = action_of(process, signal)->sa_handler;
    return handler == SIG_IGN || (handler == SIG_DFL && default_ignored(signal));
}

signal_handlers_t *signal_handlers_copy(const signal_handlers_t *source) {
    signal_handlers_t *handlers = kmalloc(sizeof(signal_handlers_t));
    if (!handlers) return NULL;
    if (source) memory_copy(handlers, source, sizeof(signal_handlers_t));
    else memory_set(handlers, 0, sizeof(signal_handlers_t));
    handlers->reference_count = 1;
    return handlers;
}

void signal_handlers_release(signal_handlers_t *handlers) {
    if (--handlers->reference_count == 0) kfree(handlers);
}

void signal_reset_on_exec(linux_process_t *process) {
    if (process->signal_handlers->reference_count > 1) {
        signal_handlers_t *own = signal_handlers_copy(process->signal_handlers);
        if (own) { signal_handlers_release(process->signal_handlers); process->signal_handlers = own; }
    }
    for (int signal = 1; signal <= LINUX_SIGNAL_COUNT; signal++) {
        struct kernel_sigaction *action = action_of(process, signal);
        if (action->sa_handler != SIG_IGN) memory_set(action, 0, sizeof(*action));
    }
}

int signal_deliverable(linux_thread_t *thread) {
    uint64_t pending = thread->pending_signals | thread->process->shared_pending;
    return (pending & ~(thread->blocked_signals & ~UNBLOCKABLE_SIGNALS)) != 0;
}

static void wake_for_signal(linux_thread_t *thread) {
    if (thread->sleeping && signal_deliverable(thread)) sched_wake(thread->thread);
}

void signal_send_thread(linux_thread_t *thread, int signal, const signal_information_t *information) {
    if (signal_ignored(thread->process, signal) && !(thread->blocked_signals & SIGNAL_BIT(signal))) return;
    thread->pending_signals |= SIGNAL_BIT(signal);
    thread->pending_information[signal - 1] = *information;
    wake_for_signal(thread);
}

void signal_send_process(linux_process_t *process, int signal, const signal_information_t *information) {
    if (signal_ignored(process, signal)) return;
    process->shared_pending |= SIGNAL_BIT(signal);
    process->shared_information[signal - 1] = *information;
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        linux_thread_t *linux = thread->linux_thread;
        if (thread->state == THREAD_DEAD || (linux->blocked_signals & SIGNAL_BIT(signal))) continue;
        if (linux->sleeping) { sched_wake(thread); break; }
    }
}

void signal_force(linux_thread_t *thread, int signal, const signal_information_t *information) {
    thread->blocked_signals &= ~SIGNAL_BIT(signal);
    struct kernel_sigaction *action = action_of(thread->process, signal);
    if (action->sa_handler == SIG_IGN) action->sa_handler = SIG_DFL;
    signal_send_thread(thread, signal, information);
}

static int dequeue_signal(linux_thread_t *thread, uint64_t allowed, signal_information_t *information) {
    uint64_t own = thread->pending_signals & allowed;
    uint64_t shared = thread->process->shared_pending & allowed;
    uint64_t candidates = own ? own : shared;
    if (!candidates) return 0;
    int signal = __builtin_ctzll(candidates) + 1;
    if (own) {
        thread->pending_signals &= ~SIGNAL_BIT(signal);
        *information = thread->pending_information[signal - 1];
    } else {
        thread->process->shared_pending &= ~SIGNAL_BIT(signal);
        *information = thread->process->shared_information[signal - 1];
    }
    return signal;
}

static void fill_siginfo(siginfo_t *destination, int signal, const signal_information_t *information) {
    memory_set(destination, 0, sizeof(siginfo_t));
    destination->si_signo = signal;
    destination->si_code  = information->code;
    if (signal == SIGSEGV || signal == SIGBUS || signal == SIGILL || signal == SIGFPE || signal == SIGTRAP) {
        destination->fields.fault.si_addr = information->address;
    } else {
        destination->fields.child.si_pid    = information->sender_pid;
        destination->fields.child.si_uid    = information->sender_uid;
        destination->fields.child.si_status = information->status;
    }
}

static int on_alternate_stack(const linux_thread_t *thread, uint64_t stack_pointer) {
    const stack_t *stack = &thread->alternate_stack;
    return !(stack->ss_flags & SS_DISABLE) &&
           stack_pointer > stack->ss_sp && stack_pointer <= stack->ss_sp + stack->ss_size;
}

static int build_signal_frame(linux_thread_t *thread, trap_frame_t *frame, int signal,
                              const struct kernel_sigaction *action, const signal_information_t *information,
                              uint64_t frame_mask) {
    uint64_t stack_pointer = frame->rsp;
    int was_on_alternate = on_alternate_stack(thread, stack_pointer);
    if ((action->sa_flags & SA_ONSTACK) && !(thread->alternate_stack.ss_flags & SS_DISABLE) && !was_on_alternate)
        stack_pointer = thread->alternate_stack.ss_sp + thread->alternate_stack.ss_size;
    else
        stack_pointer -= RED_ZONE_SIZE;

    uint64_t fpu_address = (stack_pointer - FXSAVE_SIZE) & ~(uint64_t)(FXSAVE_ALIGNMENT - 1);
    stack_pointer = fpu_address - sizeof(rt_signal_frame_t);
    stack_pointer = ((stack_pointer + 8) & ~15ULL) - 8;   /* ABI: (rsp + 8) is 16-byte aligned at function entry */
    if (!user_range_valid(stack_pointer, fpu_address + FXSAVE_SIZE - stack_pointer)) return -EFAULT;

    __asm__ volatile ("fxsave (%0)" :: "r"(fpu_address) : "memory");
    rt_signal_frame_t *signal_frame = (rt_signal_frame_t *)stack_pointer;
    memory_set(signal_frame, 0, sizeof(*signal_frame));
    signal_frame->return_address = action->sa_restorer;
    struct ucontext *context = &signal_frame->context;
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
    fill_siginfo(&signal_frame->information, signal, information);

    frame->rsp = stack_pointer;
    frame->rip = action->sa_handler;
    frame->rdi = (uint64_t)signal;
    frame->rsi = (uint64_t)&signal_frame->information;
    frame->rdx = (uint64_t)context;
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

/* Runs on every return to user mode: group exit, signal handlers, syscall restart. */
void linux_return_to_user(trap_frame_t *frame) {
    linux_thread_t *thread = linux_current_thread();
    if (!thread) return;
    linux_process_t *process = thread->process;
    int from_syscall = (frame->rax == (uint64_t)-ERESTARTSYS) && frame->error_code == 0;
    for (;;) {
        if (thread->killed || process->group_exiting) linux_thread_exit(process->group_exit_status);
        signal_information_t information;
        uint64_t allowed = ~(thread->blocked_signals & ~UNBLOCKABLE_SIGNALS);
        int signal = dequeue_signal(thread, allowed, &information);
        if (!signal) break;
        struct kernel_sigaction *action = action_of(process, signal);
        if (action->sa_handler == SIG_IGN) continue;
        if (action->sa_handler == SIG_DFL) {
            if (default_ignored(signal)) continue;
            report_fatal_signal(process, signal);
            linux_group_exit(WAIT_STATUS_SIGNALED(signal) | (default_dumps_core(signal) ? WAIT_STATUS_CORE : 0));
        }
        if (from_syscall) {
            if (action->sa_flags & SA_RESTART) restart_syscall(frame);
            else frame->rax = (uint64_t)-EINTR;
            from_syscall = 0;
        }
        uint64_t frame_mask = thread->restore_saved_mask ? thread->saved_blocked_signals : thread->blocked_signals;
        thread->restore_saved_mask = 0;
        struct kernel_sigaction delivered = *action;
        if (action->sa_flags & SA_RESETHAND) action->sa_handler = SIG_DFL;
        if (build_signal_frame(thread, frame, signal, &delivered, &information, frame_mask) < 0) {
            report_fatal_signal(process, SIGSEGV);
            linux_group_exit(WAIT_STATUS_SIGNALED(SIGSEGV) | WAIT_STATUS_CORE);
        }
        thread->blocked_signals |= delivered.sa_mask;
        if (!(delivered.sa_flags & SA_NODEFER)) thread->blocked_signals |= SIGNAL_BIT(signal);
        thread->blocked_signals &= ~UNBLOCKABLE_SIGNALS;
        break;
    }
    if (from_syscall) restart_syscall(frame);
    if (thread->restore_saved_mask) {
        thread->blocked_signals = thread->saved_blocked_signals;
        thread->restore_saved_mask = 0;
    }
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

static int linux_exception_hook(trap_frame_t *frame, uint64_t fault_address) {
    linux_thread_t *thread = linux_current_thread();
    if (!thread) return 0;
    signal_information_t information = { 0 };
    int signal;
    if (frame->vector == EXCEPTION_PAGE_FAULT) {
        uint64_t address = fault_address;
        if (address >= USER_SPACE_END && !TRAP_FRAME_USER_MODE(frame)) return 0;
        linux_process_t *process = thread->process;
        int result = process->address_space && address < USER_SPACE_END
            ? address_space_handle_fault(process->address_space, address,
                                         (frame->error_code & PAGE_FAULT_WRITE) != 0,
                                         (frame->error_code & PAGE_FAULT_INSTRUCTION) != 0)
            : SEGV_MAPERR;
        if (result == 0) return 1;
        if (!TRAP_FRAME_USER_MODE(frame) && address < NULL_PAGE_END) return 0;   /* kernel NULL dereference: panic */
        if (!TRAP_FRAME_USER_MODE(frame)) {
            report_fatal_signal(process, SIGSEGV);
            linux_group_exit(WAIT_STATUS_SIGNALED(SIGSEGV));
        }
        signal = SIGSEGV;
        information.code = result;
        information.address = address;
    } else {
        if (!TRAP_FRAME_USER_MODE(frame)) return 0;
        signal = exception_signal(frame->vector, &information.code);
        information.address = frame->rip;
        if (frame->vector == EXCEPTION_GENERAL_PROTECTION) information.address = 0;
    }
    signal_force(thread, signal, &information);
    linux_return_to_user(frame);
    return 1;
}

void linux_signal_initialize(void) { idt_set_exception_hook(linux_exception_hook); }

/* ── Syscalls ────────────────────────────────────────────────────────── */

static int64_t sys_rt_sigaction(uint64_t signal, uint64_t new_action, uint64_t old_action, uint64_t set_size) {
    if (set_size != sizeof(uint64_t) || !signal_valid(signal)) return -EINVAL;
    if (new_action && (signal == SIGKILL || signal == SIGSTOP)) return -EINVAL;
    linux_process_t *process = linux_current_process();
    struct kernel_sigaction *action = action_of(process, (int)signal);
    if (old_action) {
        if (!user_range_valid(old_action, sizeof(struct kernel_sigaction))) return -EFAULT;
        memory_copy((void *)old_action, action, sizeof(*action));
    }
    if (new_action) {
        if (!user_range_valid(new_action, sizeof(struct kernel_sigaction))) return -EFAULT;
        memory_copy(action, (const void *)new_action, sizeof(*action));
        action->sa_mask &= ~UNBLOCKABLE_SIGNALS;
        if (signal_ignored(process, (int)signal)) {
            process->shared_pending &= ~SIGNAL_BIT(signal);
            for (thread_t *thread = process->process->threads; thread; thread = thread->process_next)
                thread->linux_thread->pending_signals &= ~SIGNAL_BIT(signal);
        }
    }
    return 0;
}

static int64_t sys_rt_sigprocmask(uint64_t how, uint64_t new_set, uint64_t old_set, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    linux_thread_t *thread = linux_current_thread();
    if (old_set) {
        if (!user_range_valid(old_set, sizeof(uint64_t))) return -EFAULT;
        *(uint64_t *)old_set = thread->blocked_signals;
    }
    if (!new_set) return 0;
    if (!user_range_valid(new_set, sizeof(uint64_t))) return -EFAULT;
    uint64_t set = *(const uint64_t *)new_set;
    switch (how) {
    case SIG_BLOCK:   thread->blocked_signals |= set; break;
    case SIG_UNBLOCK: thread->blocked_signals &= ~set; break;
    case SIG_SETMASK: thread->blocked_signals = set; break;
    default: return -EINVAL;
    }
    thread->blocked_signals &= ~UNBLOCKABLE_SIGNALS;
    return 0;
}

static int64_t sys_rt_sigpending(uint64_t set, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    if (!user_range_valid(set, sizeof(uint64_t))) return -EFAULT;
    linux_thread_t *thread = linux_current_thread();
    *(uint64_t *)set = (thread->pending_signals | thread->process->shared_pending) & thread->blocked_signals;
    return 0;
}

static int64_t sys_rt_sigreturn(void) {
    trap_frame_t *frame = linux_current_frame();
    linux_thread_t *thread = linux_current_thread();
    uint64_t context_address = frame->rsp;
    if (!user_range_valid(context_address, sizeof(struct ucontext))) {
        report_fatal_signal(thread->process, SIGSEGV);
        linux_group_exit(WAIT_STATUS_SIGNALED(SIGSEGV));
    }
    const struct ucontext *context = (const struct ucontext *)context_address;
    const struct sigcontext *registers = &context->uc_mcontext;
    frame->r8  = registers->r8;  frame->r9  = registers->r9;  frame->r10 = registers->r10;
    frame->r11 = registers->r11; frame->r12 = registers->r12; frame->r13 = registers->r13;
    frame->r14 = registers->r14; frame->r15 = registers->r15;
    frame->rdi = registers->rdi; frame->rsi = registers->rsi; frame->rbp = registers->rbp;
    frame->rbx = registers->rbx; frame->rdx = registers->rdx; frame->rax = registers->rax;
    frame->rcx = registers->rcx; frame->rsp = registers->rsp; frame->rip = registers->rip;
    frame->rflags = (registers->eflags & USER_RFLAGS_MASK) | RFLAGS_DEFAULT;
    frame->cs = GDT_USER_CS | 3;
    frame->ss = GDT_USER_SS | 3;
    frame->vector = (uint64_t)-1;
    if (registers->fpstate && user_range_valid(registers->fpstate, FXSAVE_SIZE)) {
        uint8_t *scratch = thread->thread->fpu_state;   /* free while the thread runs */
        memory_copy(scratch, (const void *)registers->fpstate, FXSAVE_SIZE);
        *(uint32_t *)(scratch + FXSAVE_MXCSR_OFFSET) &= MXCSR_VALID_BITS;
        __asm__ volatile ("fxrstor (%0)" :: "r"(scratch) : "memory");
    }
    thread->blocked_signals = context->uc_sigmask & ~UNBLOCKABLE_SIGNALS;
    return (int64_t)frame->rax;
}

static int64_t sys_rt_sigsuspend(uint64_t mask, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    if (!user_range_valid(mask, sizeof(uint64_t))) return -EFAULT;
    linux_thread_t *thread = linux_current_thread();
    thread->saved_blocked_signals = thread->blocked_signals;
    thread->restore_saved_mask    = 1;
    thread->blocked_signals       = *(const uint64_t *)mask & ~UNBLOCKABLE_SIGNALS;
    while (linux_sleep(0) != WAIT_INTERRUPTED) { }
    return -EINTR;
}

static int64_t sys_rt_sigtimedwait(uint64_t set_address, uint64_t information_address,
                                   uint64_t timeout_address, uint64_t set_size) {
    if (set_size != sizeof(uint64_t)) return -EINVAL;
    if (!user_range_valid(set_address, sizeof(uint64_t))) return -EFAULT;
    uint64_t set = *(const uint64_t *)set_address & ~UNBLOCKABLE_SIGNALS;
    uint64_t deadline = 0;
    if (timeout_address) {
        if (!user_range_valid(timeout_address, sizeof(struct timespec))) return -EFAULT;
        deadline = linux_deadline_from_timespec((const struct timespec *)timeout_address, CLOCK_MONOTONIC, 0);
    }
    linux_thread_t *thread = linux_current_thread();
    uint64_t saved = thread->blocked_signals;
    thread->blocked_signals &= ~set;   /* let the waited-for signals wake us */
    for (;;) {
        signal_information_t information;
        int signal = dequeue_signal(thread, set, &information);
        if (signal) {
            thread->blocked_signals = saved;
            if (information_address && user_range_valid(information_address, sizeof(siginfo_t)))
                fill_siginfo((siginfo_t *)information_address, signal, &information);
            return signal;
        }
        if (timeout_address && !deadline) { thread->blocked_signals = saved; return -EAGAIN; }
        int result = linux_sleep(deadline);
        if (result == WAIT_TIMED_OUT) { thread->blocked_signals = saved; return -EAGAIN; }
        if (result == WAIT_INTERRUPTED && !((thread->pending_signals | thread->process->shared_pending) & set)) {
            thread->blocked_signals = saved;
            return -EINTR;
        }
    }
}

static int64_t sys_sigaltstack(uint64_t new_stack, uint64_t old_stack) {
    linux_thread_t *thread = linux_current_thread();
    trap_frame_t *frame = linux_current_frame();
    if (old_stack) {
        if (!user_range_valid(old_stack, sizeof(stack_t))) return -EFAULT;
        stack_t current = thread->alternate_stack;
        if (on_alternate_stack(thread, frame->rsp)) current.ss_flags |= SS_ONSTACK;
        memory_copy((void *)old_stack, &current, sizeof(stack_t));
    }
    if (new_stack) {
        if (!user_range_valid(new_stack, sizeof(stack_t))) return -EFAULT;
        if (on_alternate_stack(thread, frame->rsp)) return -EPERM;
        stack_t requested = *(const stack_t *)new_stack;
        if (requested.ss_flags & ~SS_DISABLE) return -EINVAL;
        if (!(requested.ss_flags & SS_DISABLE) && requested.ss_size < MINSIGSTKSZ) return -ENOMEM;
        thread->alternate_stack = requested;
    }
    return 0;
}

static signal_information_t user_signal_information(void) {
    linux_process_t *process = linux_current_process();
    signal_information_t information = { .code = SI_USER, .sender_pid = linux_pid(process), .sender_uid = process->uid };
    return information;
}

static int64_t sys_kill(int64_t pid, uint64_t signal) {
    if (signal && !signal_valid(signal)) return -EINVAL;
    signal_information_t information = user_signal_information();
    linux_process_t *self = linux_current_process();
    if (pid > 0) {
        linux_process_t *target = linux_process_find((int32_t)pid);
        if (!target) return -ESRCH;
        if (signal) signal_send_process(target, (int)signal, &information);
        return 0;
    }
    int32_t group = pid == 0 ? self->process_group : (int32_t)-pid;
    int found = 0;
    for (linux_process_t *target = linux_process_table(); target; target = target->next_in_table) {
        if (target->zombie) continue;
        if (pid == -1 ? target == self : target->process_group != group) continue;
        found = 1;
        if (signal) signal_send_process(target, (int)signal, &information);
    }
    return found ? 0 : -ESRCH;
}

static int64_t send_to_thread(int64_t group, int64_t tid, uint64_t signal) {
    if (tid <= 0 || (signal && !signal_valid(signal))) return -EINVAL;
    linux_thread_t *target = linux_thread_find((int32_t)tid);
    if (!target || (group > 0 && linux_pid(target->process) != group)) return -ESRCH;
    signal_information_t information = user_signal_information();
    information.code = SI_TKILL;
    if (signal) signal_send_thread(target, (int)signal, &information);
    return 0;
}

static int64_t sys_tkill(int64_t tid, uint64_t signal)                  { return send_to_thread(0, tid, signal); }
static int64_t sys_tgkill(int64_t group, int64_t tid, uint64_t signal) {
    if (group <= 0) return -EINVAL;
    return send_to_thread(group, tid, signal);
}

void linux_register_signal_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 13,  sys_rt_sigaction);
    SYSCALL(table, 14,  sys_rt_sigprocmask);
    SYSCALL(table, 15,  sys_rt_sigreturn);
    SYSCALL(table, 62,  sys_kill);
    SYSCALL(table, 127, sys_rt_sigpending);
    SYSCALL(table, 128, sys_rt_sigtimedwait);
    SYSCALL(table, 130, sys_rt_sigsuspend);
    SYSCALL(table, 131, sys_sigaltstack);
    SYSCALL(table, 200, sys_tkill);
    SYSCALL(table, 234, sys_tgkill);
}
