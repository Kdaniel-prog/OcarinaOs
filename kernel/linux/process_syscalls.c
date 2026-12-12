#include "task.h"
#include "cpu/msr.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/mm/pmm.h"
#include <stddef.h>

#define CLONE_ARGUMENTS_MINIMUM_SIZE 64
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define COMMAND_NAME_LENGTH 16
#define CPU_MASK_BYTES 8

static void write_fs_base(uint64_t value) {
    sched_current()->fs_base = value;
    msr_write(MSR_FS_BASE, value);
}

/* Inside the kernel the user GS base sits in MSR_KERNEL_GS_BASE; swapgs puts it back on return. */
static void write_gs_base(uint64_t value) {
    sched_current()->gs_base = value;
    msr_write(MSR_KERNEL_GS_BASE, value);
}

/* ── clone / fork / vfork ────────────────────────────────────────────── */

static int setup_child_process(linux_process_t *parent, linux_process_t *child, uint64_t flags) {
    if (flags & CLONE_VM) {
        pmm_free(child->process->pagemap);
        child->address_space = parent->address_space;
        child->address_space->reference_count++;
    } else {
        child->address_space = address_space_clone(parent->address_space, child->process->pagemap);
        if (!child->address_space) return -ENOMEM;
    }
    child->process->pagemap = child->address_space->pagemap;
    if (flags & CLONE_FILES) { child->files = parent->files; child->files->reference_count++; }
    else child->files = fd_table_copy(parent->files);
    if (flags & CLONE_SIGHAND) { child->signal_handlers = parent->signal_handlers; child->signal_handlers->reference_count++; }
    else child->signal_handlers = signal_handlers_copy(parent->signal_handlers);
    if (!child->files || !child->signal_handlers) return -ENOMEM;
    child->exit_signal = (int)(flags & CSIGNAL);
    return 0;
}

static int64_t do_clone(uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls) {
    if ((flags & CLONE_THREAD) && (!(flags & CLONE_SIGHAND) || !(flags & CLONE_VM))) return -EINVAL;
    if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) return -EINVAL;
    linux_free_dead_processes();
    linux_process_t *parent = linux_current_process();
    linux_thread_t *self = linux_current_thread();
    linux_process_t *target = parent;
    if (!(flags & CLONE_THREAD)) {
        target = linux_process_create((flags & CLONE_PARENT) && parent->parent ? parent->parent : parent);
        if (!target) return -ENOMEM;
        if (setup_child_process(parent, target, flags) < 0) { linux_process_free(target); return -ENOMEM; }
    }

    trap_frame_t frame = *linux_current_frame();
    frame.rax = 0;
    if (stack) frame.rsp = stack;
    linux_thread_t *child = linux_thread_create(target, &frame);
    if (!child) {
        if (target != parent) linux_process_free(target);
        return -ENOMEM;
    }
    thread_t *thread = child->thread;
    __asm__ volatile ("fxsave (%0)" :: "r"(thread->fpu_state) : "memory");
    thread->fs_base = (flags & CLONE_SETTLS) ? tls : sched_current()->fs_base;
    thread->gs_base = sched_current()->gs_base;
    child->blocked_signals = self->blocked_signals;
    child->alternate_stack = (flags & CLONE_VM) && !(flags & CLONE_VFORK) ? (stack_t){ .ss_flags = SS_DISABLE }
                                                                         : self->alternate_stack;
    int32_t tid = (int32_t)thread->tid;
    if (flags & CLONE_CHILD_CLEARTID) child->clear_child_tid = child_tid;
    if ((flags & CLONE_PARENT_SETTID) && user_range_valid(parent_tid, sizeof(int32_t))) *(int32_t *)parent_tid = tid;
    if ((flags & CLONE_CHILD_SETTID) && user_range_valid(child_tid, sizeof(int32_t)))
        address_space_write(target->address_space, child_tid, &tid, sizeof(tid));

    sched_add_thread(thread);
    if (flags & CLONE_VFORK) {
        while (!target->vfork_done) linux_wait_queue_sleep_uninterruptible(&target->vfork_waiters);
    }
    return tid;
}

static int64_t sys_clone(uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls) {
    return do_clone(flags, stack, parent_tid, child_tid, tls);
}

static int64_t sys_clone3(uint64_t arguments_address, uint64_t size) {
    if (size < CLONE_ARGUMENTS_MINIMUM_SIZE) return -EINVAL;
    if (!user_range_valid(arguments_address, CLONE_ARGUMENTS_MINIMUM_SIZE)) return -EFAULT;
    const struct clone_args *arguments = (const struct clone_args *)arguments_address;
    if (arguments->exit_signal & ~(uint64_t)CSIGNAL) return -EINVAL;
    uint64_t stack = arguments->stack ? arguments->stack + arguments->stack_size : 0;
    return do_clone(arguments->flags | arguments->exit_signal, stack,
                    arguments->parent_tid, arguments->child_tid, arguments->tls);
}

static int64_t sys_fork(void)  { return do_clone(SIGCHLD, 0, 0, 0, 0); }
static int64_t sys_vfork(void) { return do_clone(CLONE_VM | CLONE_VFORK | SIGCHLD, 0, 0, 0, 0); }

/* Every pointer of a NULL-terminated argv/envp array must be a user address. */
static int user_string_array_valid(uint64_t array) {
    if (!array) return 1;
    for (uint64_t index = 0; ; index++) {
        uint64_t slot = array + index * sizeof(uint64_t);
        if (!user_range_valid(slot, sizeof(uint64_t))) return 0;
        uint64_t string = *(const uint64_t *)slot;
        if (!string) return 1;
        if (!user_string_valid(string)) return 0;
    }
}

static int64_t sys_execveat(int64_t dirfd, uint64_t path, uint64_t argv, uint64_t envp, uint64_t flags) {
    if (flags & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;
    char resolved[VFS_PATH_MAX];
    int result = linux_resolve_path((int)dirfd, (const char *)path, resolved);
    if (result < 0) return result;
    if (!user_string_array_valid(argv) || !user_string_array_valid(envp)) return -EFAULT;
    return linux_exec(linux_current_process(), resolved, (const char *const *)argv,
                      (const char *const *)envp, linux_current_frame());
}

static int64_t sys_execve(uint64_t path, uint64_t argv, uint64_t envp) {
    return sys_execveat(AT_FDCWD, path, argv, envp, 0);
}

static int64_t sys_exit(uint64_t code)       { linux_thread_exit(WAIT_STATUS_EXITED((int)code)); }
static int64_t sys_exit_group(uint64_t code) { linux_group_exit(WAIT_STATUS_EXITED((int)code)); }

/* ── wait4 / waitid ──────────────────────────────────────────────────── */

static int child_matches(const linux_process_t *self, const linux_process_t *child, int64_t pid) {
    if (pid > 0)   return linux_pid(child) == pid;
    if (pid == 0)  return child->process_group == self->process_group;
    if (pid < -1)  return child->process_group == -pid;
    return 1;
}

/* Finds a matching zombie child; returns it, NULL when only live children match, or sets *no_children. */
static linux_process_t *find_zombie_child(linux_process_t *self, int64_t pid, int *no_children) {
    *no_children = 1;
    for (linux_process_t *child = self->first_child; child; child = child->next_sibling) {
        if (!child_matches(self, child, pid)) continue;
        *no_children = 0;
        if (child->zombie) return child;
    }
    return NULL;
}

static int64_t wait_for_child(int64_t pid, uint64_t options, linux_process_t **found) {
    linux_process_t *self = linux_current_process();
    for (;;) {
        int no_children;
        linux_process_t *child = find_zombie_child(self, pid, &no_children);
        if (child) { *found = child; return 0; }
        if (no_children) return -ECHILD;
        if (options & WNOHANG) { *found = NULL; return 0; }
        if (linux_wait_queue_sleep(&self->child_events, 0) == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
}

static int64_t sys_wait4(int64_t pid, uint64_t status_address, uint64_t options, uint64_t usage_address) {
    if (options & ~(uint64_t)(WNOHANG | WUNTRACED | __WALL | __WCLONE)) return -EINVAL;
    if (status_address && !user_range_valid(status_address, sizeof(int32_t))) return -EFAULT;
    linux_process_t *child;
    int64_t result = wait_for_child(pid, options, &child);
    if (result < 0 || !child) return result;
    int32_t child_pid = linux_pid(child);
    if (status_address) *(int32_t *)status_address = child->wait_status;
    if (usage_address && user_range_valid(usage_address, sizeof(struct rusage)))
        memory_set((void *)usage_address, 0, sizeof(struct rusage));
    linux_process_free(child);
    return child_pid;
}

static int64_t sys_waitid(uint64_t id_type, int64_t id, uint64_t information_address, uint64_t options) {
    if (!(options & WEXITED)) return -EINVAL;
    int64_t pid = id_type == P_ALL ? -1 : id_type == P_PID ? id : id_type == P_PGID ? -id : 0;
    if (id_type > P_PGID) return -EINVAL;
    linux_process_t *child;
    int64_t result = wait_for_child(pid, options, &child);
    if (result < 0) return result;
    if (information_address) {
        if (!user_range_valid(information_address, sizeof(siginfo_t))) return -EFAULT;
        siginfo_t *information = (siginfo_t *)information_address;
        memory_set(information, 0, sizeof(*information));
        if (child) {
            int32_t status = child->wait_status;
            information->si_signo = SIGCHLD;
            information->si_code  = (status & 0x7F) ? CLD_KILLED : CLD_EXITED;
            information->fields.child.si_pid    = linux_pid(child);
            information->fields.child.si_uid    = child->uid;
            information->fields.child.si_status = (status & 0x7F) ? (status & 0x7F) : ((status >> 8) & 0xFF);
        }
    }
    if (child && !(options & WNOWAIT)) linux_process_free(child);
    return 0;
}

/* ── Identity ────────────────────────────────────────────────────────── */

static int64_t sys_getpid(void)  { return linux_pid(linux_current_process()); }
static int64_t sys_gettid(void)  { return (int64_t)sched_current()->tid; }
static int64_t sys_getppid(void) {
    linux_process_t *parent = linux_current_process()->parent;
    return parent ? linux_pid(parent) : 0;
}
static int64_t sys_getuid(void)  { return linux_current_process()->uid; }
static int64_t sys_getgid(void)  { return linux_current_process()->gid; }
static int64_t sys_setuid(uint64_t uid) { linux_current_process()->uid = (uint32_t)uid; return 0; }
static int64_t sys_setgid(uint64_t gid) { linux_current_process()->gid = (uint32_t)gid; return 0; }

static int64_t sys_getresuid(uint64_t real, uint64_t effective, uint64_t saved) {
    uint64_t addresses[3] = { real, effective, saved };
    for (int index = 0; index < 3; index++) {
        if (!user_range_valid(addresses[index], sizeof(uint32_t))) return -EFAULT;
        *(uint32_t *)addresses[index] = linux_current_process()->uid;
    }
    return 0;
}

static int64_t sys_getresgid(uint64_t real, uint64_t effective, uint64_t saved) {
    uint64_t addresses[3] = { real, effective, saved };
    for (int index = 0; index < 3; index++) {
        if (!user_range_valid(addresses[index], sizeof(uint32_t))) return -EFAULT;
        *(uint32_t *)addresses[index] = linux_current_process()->gid;
    }
    return 0;
}

static int64_t sys_getgroups(uint64_t size) { (void)size; return 0; }
static int64_t sys_accept_identity_change(void) { return 0; }

static int64_t sys_set_tid_address(uint64_t address) {
    linux_current_thread()->clear_child_tid = address;
    return (int64_t)sched_current()->tid;
}

static int64_t sys_arch_prctl(uint64_t code, uint64_t address) {
    switch (code) {
    case ARCH_SET_FS:
        if (address >= USER_SPACE_END) return -EPERM;
        write_fs_base(address);
        return 0;
    case ARCH_SET_GS:
        if (address >= USER_SPACE_END) return -EPERM;
        write_gs_base(address);
        return 0;
    case ARCH_GET_FS:
    case ARCH_GET_GS:
        if (!user_range_valid(address, sizeof(uint64_t))) return -EFAULT;
        *(uint64_t *)address = code == ARCH_GET_FS ? sched_current()->fs_base : sched_current()->gs_base;
        return 0;
    default:
        return -EINVAL;
    }
}

/* ── Process groups and sessions ─────────────────────────────────────── */

static int64_t sys_setpgid(int64_t pid, int64_t group) {
    linux_process_t *self = linux_current_process();
    linux_process_t *target = pid ? linux_process_find((int32_t)pid) : self;
    if (!target || (target != self && target->parent != self)) return -ESRCH;
    if (group < 0) return -EINVAL;
    target->process_group = group ? (int32_t)group : linux_pid(target);
    return 0;
}

static int64_t sys_getpgid(int64_t pid) {
    linux_process_t *target = pid ? linux_process_find((int32_t)pid) : linux_current_process();
    return target ? target->process_group : -ESRCH;
}

static int64_t sys_getpgrp(void) { return linux_current_process()->process_group; }

static int64_t sys_setsid(void) {
    linux_process_t *self = linux_current_process();
    if (self->process_group == linux_pid(self)) return -EPERM;
    self->session = self->process_group = linux_pid(self);
    return self->session;
}

static int64_t sys_getsid(int64_t pid) {
    linux_process_t *target = pid ? linux_process_find((int32_t)pid) : linux_current_process();
    return target ? target->session : -ESRCH;
}

/* ── Misc process state ──────────────────────────────────────────────── */

static int64_t sys_umask(uint64_t mask) {
    linux_process_t *self = linux_current_process();
    uint32_t previous = self->umask;
    self->umask = (uint32_t)mask & 0777;
    return previous;
}

static int64_t sys_prctl(uint64_t option, uint64_t argument) {
    linux_process_t *self = linux_current_process();
    if (option == PR_SET_NAME) {
        if (!user_string_valid(argument)) return -EFAULT;
        string_copy(self->command_name, (const char *)argument, COMMAND_NAME_LENGTH);
        return 0;
    }
    if (option == PR_GET_NAME) {
        if (!user_range_valid(argument, COMMAND_NAME_LENGTH)) return -EFAULT;
        memory_copy((void *)argument, self->command_name, COMMAND_NAME_LENGTH);
        return 0;
    }
    return -EINVAL;
}

static int64_t sys_sched_yield(void) { sched_yield(); return 0; }

static int64_t sys_sched_getaffinity(int64_t pid, uint64_t size, uint64_t mask_address) {
    (void)pid;
    if (size < CPU_MASK_BYTES) return -EINVAL;
    if (!user_range_valid(mask_address, size)) return -EFAULT;
    memory_set((void *)mask_address, 0, size);
    *(uint8_t *)mask_address = 1;
    return CPU_MASK_BYTES;
}

static int64_t sys_getrusage(int64_t who, uint64_t usage_address) {
    (void)who;
    if (!user_range_valid(usage_address, sizeof(struct rusage))) return -EFAULT;
    memory_set((void *)usage_address, 0, sizeof(struct rusage));
    return 0;
}

void linux_register_process_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 24,  sys_sched_yield);
    SYSCALL(table, 39,  sys_getpid);
    SYSCALL(table, 56,  sys_clone);
    SYSCALL(table, 57,  sys_fork);
    SYSCALL(table, 58,  sys_vfork);
    SYSCALL(table, 59,  sys_execve);
    SYSCALL(table, 60,  sys_exit);
    SYSCALL(table, 61,  sys_wait4);
    SYSCALL(table, 95,  sys_umask);
    SYSCALL(table, 98,  sys_getrusage);
    SYSCALL(table, 102, sys_getuid);
    SYSCALL(table, 104, sys_getgid);
    SYSCALL(table, 105, sys_setuid);
    SYSCALL(table, 106, sys_setgid);
    SYSCALL(table, 107, sys_getuid);    /* geteuid */
    SYSCALL(table, 108, sys_getgid);    /* getegid */
    SYSCALL(table, 109, sys_setpgid);
    SYSCALL(table, 110, sys_getppid);
    SYSCALL(table, 111, sys_getpgrp);
    SYSCALL(table, 112, sys_setsid);
    SYSCALL(table, 113, sys_accept_identity_change);   /* setreuid */
    SYSCALL(table, 114, sys_accept_identity_change);   /* setregid */
    SYSCALL(table, 115, sys_getgroups);
    SYSCALL(table, 116, sys_accept_identity_change);   /* setgroups */
    SYSCALL(table, 117, sys_accept_identity_change);   /* setresuid */
    SYSCALL(table, 118, sys_getresuid);
    SYSCALL(table, 119, sys_accept_identity_change);   /* setresgid */
    SYSCALL(table, 120, sys_getresgid);
    SYSCALL(table, 121, sys_getpgid);
    SYSCALL(table, 124, sys_getsid);
    SYSCALL(table, 157, sys_prctl);
    SYSCALL(table, 158, sys_arch_prctl);
    SYSCALL(table, 186, sys_gettid);
    SYSCALL(table, 204, sys_sched_getaffinity);
    SYSCALL(table, 218, sys_set_tid_address);
    SYSCALL(table, 231, sys_exit_group);
    SYSCALL(table, 247, sys_waitid);
    SYSCALL(table, 322, sys_execveat);
    SYSCALL(table, 435, sys_clone3);
}
