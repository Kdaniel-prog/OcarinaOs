#include "task.h"
#include "process_lock.h"
#include "hal/cpu/msr.h"
#include "sched/sched.h"
#include "sched/kernel_lock.h"
#include "mm/physical/pmm.h"
#include "mm/heap/heap.h"
#include "compatibility/linux/loader/elf_loader.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "compatibility/linux/terminal/terminal.h"
#include <stddef.h>

#define CLONE_ARGUMENTS_SIZE_VERSION_0 64
#define CLONE_ARGUMENTS_SIZE_VERSION_2 88
#define MAX_PID_NS_LEVEL               32
#define LEGACY_CLONE_FLAGS             0xFFFFFFFFULL   /* clone(2) takes the lower 32 bits only */
#define CLONE_ARGUMENTS_SIZE_MAXIMUM   4096   /* PAGE_SIZE: larger sizes fail with E2BIG */
#define CLONE_SUPPORTED_FLAGS (CSIGNAL | CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_PTRACE | CLONE_VFORK | \
                               CLONE_PARENT | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | \
                               CLONE_CHILD_CLEARTID | CLONE_DETACHED | CLONE_UNTRACED | CLONE_CHILD_SETTID | CLONE_IO | \
                               CLONE_INTO_CGROUP | CLONE_NEWCGROUP | NAMESPACE_CLONE_FLAGS | CLONE_CLEAR_SIGHAND)
#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1
#define NANOSECONDS_PER_SECOND      1000000000ULL
#define NANOSECONDS_PER_MICROSECOND 1000ULL
#define KILOBYTES_PER_PAGE          4
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_OCARINA_SET_NO_NETWORK 0x4F430001   // OcarinaOs: "OC" prefix, as Yama's PR_SET_PTRACER uses "Ya"
#define PR_OCARINA_GET_NO_NETWORK 0x4F430002
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#define COMMAND_NAME_LENGTH 16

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
    if (flags & CLONE_FILES) { child->files = parent->files; fd_table_retain(child->files); }
    else child->files = fd_table_copy(parent->files);
    if (flags & CLONE_SIGHAND) {
        child->signal_handlers = parent->signal_handlers;
        __atomic_add_fetch(&child->signal_handlers->reference_count, 1, __ATOMIC_RELAXED);
    }
    else child->signal_handlers = signal_handlers_copy(parent->signal_handlers);
    if (!child->files || !child->signal_handlers) return -ENOMEM;
    if (flags & CLONE_CLEAR_SIGHAND) signal_reset_on_exec(child);
    child->exit_signal = (int)(flags & CSIGNAL);
    namespace_process_forked(child, parent);
    return 0;
}

/* Linux kernel_clone_args: what clone, clone3, fork and vfork ask for. */
typedef struct clone_request {
    uint64_t flags;         /* with the exit signal in CSIGNAL */
    uint64_t stack, parent_tid, child_tid, tls;
    int      cgroup;        /* CLONE_INTO_CGROUP: descriptor of the cgroup directory */
} clone_request_t;

/* The new process starts in the caller's cgroup, or in the one CLONE_INTO_CGROUP names; CLONE_NEWCGROUP makes that cgroup its namespace root. */
static linux_process_t *child_process_create(linux_process_t *parent, const clone_request_t *request, int64_t *error) {
    uint64_t flags = request->flags;
    linux_process_t *target = linux_process_create(parent);
    if (!target) { *error = -ENOMEM; return NULL; }
    cgroup_process_create(target, parent);
    *error = (flags & CLONE_INTO_CGROUP) ? cgroup_process_clone_into(target, request->cgroup, 0) : 0;
    if (*error == 0 && (flags & CLONE_NEWCGROUP)) *error = cgroup_namespace_unshare(target);
    if (*error == 0 && setup_child_process(parent, target, flags) < 0) *error = -ENOMEM;
    if (*error == 0 && (flags & NAMESPACE_CLONE_FLAGS)) *error = namespace_unshare(target, flags);
    if (*error == 0) {
        linux_process_publish(target, (flags & CLONE_PARENT) != 0);
        return target;
    }
    linux_process_release(target);
    return NULL;
}

/* The copy still runs under the kernel lock: the address-space copy allocates with reclaim, chdir changes the cwd under it. */
static linux_process_t *child_process_create_locked(linux_process_t *parent, const clone_request_t *request, int64_t *error) {
    kernel_lock_acquire();
    linux_process_t *child = child_process_create(parent, request, error);
    kernel_lock_release();
    return child;
}

/* A child that never ran: its copied address space goes down under the kernel lock, like the copy. */
static void child_process_discard(linux_process_t *child) {
    kernel_lock_acquire();
    linux_process_release(child);
    kernel_lock_release();
}

/* CLONE_CHILD_SETTID writes into the child's space, which may fault pages in with reclaim (the kernel lock). */
static void child_tid_store(address_space_t *space, uint64_t address, int32_t tid) {
    if (!user_range_valid(address, sizeof(int32_t))) return;
    kernel_lock_acquire();
    address_space_write(space, address, &tid, sizeof(tid));
    kernel_lock_release();
}

static int vfork_released(void *process) { return ((const linux_process_t *)process)->vfork_done; }

static int64_t do_clone(const clone_request_t *request) {
    uint64_t flags = request->flags, stack = request->stack, tls = request->tls;
    if (flags & ~CLONE_SUPPORTED_FLAGS) return -EINVAL;   /* Unsupported clone flags. */
    if ((flags & CLONE_SETTLS) && tls >= USER_SPACE_END) return -EPERM;
    if ((flags & CLONE_THREAD) && (!(flags & CLONE_SIGHAND) || !(flags & CLONE_VM))) return -EINVAL;
    if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) return -EINVAL;
    if ((flags & CLONE_SIGHAND) && (flags & CLONE_CLEAR_SIGHAND)) return -EINVAL;
    if ((flags & NAMESPACE_CLONE_FLAGS) && (flags & CLONE_THREAD)) return -EINVAL;   /* namespaces belong to the whole process here */
    if ((flags & NAMESPACE_CLONE_FLAGS) && !capable(CAP_SYS_ADMIN)) return -EPERM;
    linux_process_t *parent = linux_current_process();
    if ((flags & CLONE_PARENT) && parent == linux_init_process()) return -EINVAL;   /* init has no parent to share */
    linux_thread_t *self = linux_current_thread();
    int64_t limited = linux_process_limit_check(self->credentials, parent);
    if (limited < 0) return limited;
    // A thread that exit_group or execve has killed must not add threads they would miss (Linux copy_process).
    if (self->killed || parent->group_exiting) return -EINTR;
    linux_process_t *target = parent;
    int64_t error = 0;
    if ((flags & (CLONE_THREAD | CLONE_INTO_CGROUP)) == (CLONE_THREAD | CLONE_INTO_CGROUP))
        error = cgroup_process_clone_into(parent, request->cgroup, 1);
    else if (!(flags & CLONE_THREAD) && !(target = child_process_create_locked(parent, request, &error)))
        return error;
    if (error < 0) return error;
    if ((error = cgroup_task_charge(target)) < 0) {
        if (target != parent) child_process_discard(target);
        return error;
    }

    trap_frame_t frame = *linux_current_frame();
    frame.rax = 0;
    if (stack) frame.rsp = stack;
    linux_thread_t *child = linux_thread_create(target, &frame, self->credentials, self);
    if (!child) {
        cgroup_task_uncharge(target);
        if (target != parent) child_process_discard(target);
        return self->killed || parent->group_exiting ? -EINTR : -ENOMEM;
    }
    thread_t *thread = child->thread;
    __asm__ volatile ("fxsave (%0)" :: "r"(thread->fpu_state) : "memory");
    thread->fs_base = (flags & CLONE_SETTLS) ? tls : sched_current()->fs_base;
    thread->gs_base = sched_current()->gs_base;
    child->no_new_privileges = self->no_new_privileges;
    child->alternate_stack = (flags & CLONE_VM) && !(flags & CLONE_VFORK) ? (stack_t){ .ss_flags = SS_DISABLE }
                                                                         : self->alternate_stack;
    int32_t tid = (int32_t)thread->tid;
    if (flags & CLONE_CHILD_CLEARTID) child->clear_child_tid = request->child_tid;
    if (flags & CLONE_PARENT_SETTID) put_user(tid, request->parent_tid);   /* Linux ignores a fault here too */
    if (flags & CLONE_CHILD_SETTID) child_tid_store(target->address_space, request->child_tid, tid);

    sched_add_thread(thread);
    while ((flags & CLONE_VFORK) && !target->vfork_done)
        if (linux_wait_queue_sleep_killable(&target->vfork_waiters, vfork_released, target) == WAIT_INTERRUPTED) break;
    return tid;
}

/* Legacy clone takes the low 32 flag bits only (Linux lower_32_bits): CLONE_CLEAR_SIGHAND is clone3-only. */
static int64_t sys_clone(uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls) {
    clone_request_t request = { .flags = flags & LEGACY_CLONE_FLAGS, .stack = stack, .parent_tid = parent_tid, .child_tid = child_tid, .tls = tls };
    return do_clone(&request);
}

/* Bytes past the kernel's struct clone_args must be zero (Linux copy_struct_from_user). */
static int64_t user_tail_is_zero(uint64_t address, uint64_t length) {
    uint8_t chunk[64];
    while (length) {
        uint64_t size = length < sizeof(chunk) ? length : sizeof(chunk);
        if (copy_from_user(chunk, address, size) < 0) return -EFAULT;
        for (uint64_t index = 0; index < size; index++) if (chunk[index]) return -E2BIG;
        address += size;
        length -= size;
    }
    return 0;
}

static int64_t sys_clone3(uint64_t arguments_address, uint64_t size) {
    if (size > CLONE_ARGUMENTS_SIZE_MAXIMUM) return -E2BIG;
    if (size < CLONE_ARGUMENTS_SIZE_VERSION_0) return -EINVAL;
    struct clone_args arguments = { 0 };
    uint64_t known = size < sizeof(arguments) ? size : sizeof(arguments);
    if (copy_from_user(&arguments, arguments_address, known) < 0) return -EFAULT;
    if (size > sizeof(arguments)) {
        int64_t tail = user_tail_is_zero(arguments_address + sizeof(arguments), size - sizeof(arguments));
        if (tail < 0) return tail;
    }
    if ((arguments.exit_signal & ~(uint64_t)CSIGNAL) || arguments.exit_signal > LINUX_SIGNAL_COUNT) return -EINVAL;
    if (arguments.flags & (CLONE_DETACHED | CSIGNAL)) return -EINVAL;   /* clone3 takes the signal in exit_signal */
    if ((arguments.flags & CLONE_INTO_CGROUP) && (arguments.cgroup > INT32_MAX || size < CLONE_ARGUMENTS_SIZE_VERSION_2)) return -EINVAL;
    if (arguments.set_tid_size > MAX_PID_NS_LEVEL || !arguments.set_tid != !arguments.set_tid_size) return -EINVAL;
    if (arguments.set_tid_size) return -EPERM;   /* choosing pids needs CAP_CHECKPOINT_RESTORE, which nobody has here */
    clone_request_t request = {
        .flags = arguments.flags | arguments.exit_signal, .stack = arguments.stack ? arguments.stack + arguments.stack_size : 0,
        .parent_tid = arguments.parent_tid, .child_tid = arguments.child_tid, .tls = arguments.tls, .cgroup = (int)arguments.cgroup,
    };
    return do_clone(&request);
}

static int64_t sys_fork(void) {
    clone_request_t request = { .flags = SIGCHLD };
    return do_clone(&request);
}

static int64_t sys_vfork(void) {
    clone_request_t request = { .flags = CLONE_VM | CLONE_VFORK | SIGCHLD };
    return do_clone(&request);
}

/* argv and envp copied into the kernel before exec discards the old image: strings back to back, then the arrays. */
typedef struct exec_arguments {
    char        *strings;
    uint64_t     used;
    const char **pointers;   /* argv, NULL, envp, NULL */
    int          argument_count, environment_count;
} exec_arguments_t;

/* Copies one NULL-terminated user array of strings; NULL means empty, as in Linux. */
static int copy_string_array_from_user(exec_arguments_t *arguments, uint64_t user_array, int *count) {
    *count = 0;
    if (!user_array) return 0;
    for (;;) {
        if (*count >= ELF_ARGUMENT_COUNT_LIMIT) return -E2BIG;
        uint64_t string_address;
        if (get_user(string_address, user_array + (uint64_t)*count * sizeof(uint64_t)) < 0) return -EFAULT;
        if (!string_address) return 0;
        uint64_t capacity = ELF_STACK_STRING_LIMIT - arguments->used;
        int64_t length = copy_string_from_user(arguments->strings + arguments->used, string_address, capacity);
        if (length < 0) return (int)length;
        if ((uint64_t)length == capacity) return -E2BIG;
        arguments->used += (uint64_t)length + 1;
        (*count)++;
    }
}

static void exec_arguments_free(exec_arguments_t *arguments) {
    kfree(arguments->strings);
    kfree(arguments->pointers);
}

static int exec_arguments_copy(exec_arguments_t *arguments, uint64_t user_argv, uint64_t user_envp) {
    *arguments = (exec_arguments_t){ 0 };
    arguments->strings = kmalloc(ELF_STACK_STRING_LIMIT);
    if (!arguments->strings) return -ENOMEM;
    int result = copy_string_array_from_user(arguments, user_argv, &arguments->argument_count);
    if (result == 0) result = copy_string_array_from_user(arguments, user_envp, &arguments->environment_count);
    if (result < 0) return result;
    int total = arguments->argument_count + arguments->environment_count;
    arguments->pointers = kmalloc((uint64_t)(total + 2) * sizeof(char *));
    if (!arguments->pointers) return -ENOMEM;
    const char *cursor = arguments->strings;
    int slot = 0;
    for (int index = 0; index < total; index++) {
        if (index == arguments->argument_count) arguments->pointers[slot++] = NULL;
        arguments->pointers[slot++] = cursor;
        cursor += string_length(cursor) + 1;
    }
    if (total == arguments->argument_count) arguments->pointers[slot++] = NULL;
    arguments->pointers[slot] = NULL;
    return 0;
}

static int64_t sys_execveat(int64_t dirfd, uint64_t path, uint64_t argv, uint64_t envp, uint64_t flags) {
    if (flags & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;
    char resolved[VFS_PATH_MAX];
    int64_t result = linux_resolve_path((int)dirfd, path, resolved);
    if (result < 0) return result;
    result = linux_exec_limit_check();
    if (result < 0) return result;
    exec_arguments_t arguments;
    result = exec_arguments_copy(&arguments, argv, envp);
    if (result == 0) {
        const char *const *argument_pointers = arguments.pointers;
        result = linux_exec(linux_current_process(), resolved, argument_pointers,
                            argument_pointers + arguments.argument_count + 1, linux_current_frame());
    }
    exec_arguments_free(&arguments);
    return result;
}

static int64_t sys_execve(uint64_t path, uint64_t argv, uint64_t envp) {
    return sys_execveat(AT_FDCWD, path, argv, envp, 0);
}

static int64_t sys_exit(uint64_t code)       { linux_thread_exit(WAIT_STATUS_EXITED((int)code)); }
static int64_t sys_exit_group(uint64_t code) { linux_group_exit(WAIT_STATUS_EXITED((int)code)); }

/* ── wait4 / waitid ──────────────────────────────────────────────────── */

static int child_matches(const linux_process_t *self, const linux_process_t *child, int64_t pid) {
    if (child->reap_pending) return 0;
    if (pid > 0)   return linux_pid(child) == pid;
    if (pid == 0)  return child->process_group == self->process_group;
    if (pid < -1)  return child->process_group == -pid;
    return 1;
}

typedef enum { WAIT_EVENT_NONE, WAIT_EVENT_EXITED, WAIT_EVENT_STOPPED, WAIT_EVENT_CONTINUED } wait_event_t;

/* What a wait collected, copied under the process lock: once it is dropped a child that is not claimed may be reaped by another parent. */
typedef struct child_report {
    linux_process_t *claimed;      /* a zombie this wait reaps, held back from every other waiter */
    wait_event_t     event;
    int32_t          pid;
    int32_t          status;       /* the wait4 status word */
    uint32_t         uid;
    int              stop_signal;
    struct rusage    usage;
} child_report_t;

/* What a wait with options can collect from child: its exit, an unreported stop (WUNTRACED) or continue (WCONTINUED). */
static wait_event_t child_event(const linux_process_t *child, uint64_t options) {
    if (child->zombie) return (options & WEXITED) && child->exit_notified ? WAIT_EVENT_EXITED : WAIT_EVENT_NONE;
    if (child->stop_unreported && (options & WUNTRACED)) return WAIT_EVENT_STOPPED;
    if (child->continue_unreported && (options & WCONTINUED)) return WAIT_EVENT_CONTINUED;
    return WAIT_EVENT_NONE;
}

/* The wait(2) status word of a stop is signal << 8 | 0x7f, of a continue 0xffff. */
static int32_t event_status(const linux_process_t *child, wait_event_t event) {
    if (event == WAIT_EVENT_STOPPED) return (child->stop_signal << 8) | WAIT_STATUS_STOPPED_MARK;
    return event == WAIT_EVENT_CONTINUED ? WAIT_STATUS_CONTINUED : child->wait_status;
}

/* ── Resource usage ──────────────────────────────────────────────────── */

static struct timeval timeval_from_nanoseconds(uint64_t nanoseconds) {
    return (struct timeval){ .tv_sec = (int64_t)(nanoseconds / NANOSECONDS_PER_SECOND),
                             .tv_usec = (int64_t)(nanoseconds % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND) };
}

static void rusage_fill(struct rusage *usage, const accounting_totals_t *totals, uint64_t peak_resident_pages) {
    memory_set(usage, 0, sizeof(*usage));
    usage->ru_utime  = timeval_from_nanoseconds(totals->user_nanoseconds);
    usage->ru_stime  = timeval_from_nanoseconds(totals->system_nanoseconds);
    usage->ru_maxrss = (int64_t)(peak_resident_pages * KILOBYTES_PER_PAGE);
    usage->ru_minflt = (int64_t)totals->minor_faults;
    usage->ru_majflt = (int64_t)totals->major_faults;
    usage->ru_nvcsw  = (int64_t)totals->voluntary_switches;
    usage->ru_nivcsw = (int64_t)totals->involuntary_switches;
}

/* Under the process lock (the thread list and the address space): the child's own totals and those of its reaped children. */
static void child_rusage(linux_process_t *child, struct rusage *usage) {
    accounting_totals_t totals;
    accounting_process(child, &totals);
    accounting_totals_add(&totals, &child->children);
    uint64_t peak = accounting_peak_resident_pages(child);
    rusage_fill(usage, &totals, peak > child->children_peak_resident_pages ? peak : child->children_peak_resident_pages);
}

typedef struct child_search {
    linux_process_t *self;
    int64_t          pid;
    uint64_t         options;      /* WNOWAIT leaves the event for the next wait */
    int              wants_usage;  /* wait4 reports the child's resource usage */
    child_report_t  *report;
    int              found;
} child_search_t;

static void report_fill(const child_search_t *search, linux_process_t *child, wait_event_t event) {
    child_report_t *report = search->report;
    *report = (child_report_t){ .event = event, .pid = linux_pid(child), .status = event_status(child, event),
                                .stop_signal = child->stop_signal };
    const credentials_t *credentials = event == WAIT_EVENT_EXITED ? NULL : linux_process_credentials(child);
    report->uid = credentials ? credentials->uid : child->exit_uid;
    if (search->wants_usage) child_rusage(child, &report->usage);
}

/* The event is consumed under the same hold: a stop or continue is not reported again, a zombie is claimed for this wait. */
static void event_consume(const child_search_t *search, linux_process_t *child, wait_event_t event) {
    if (search->options & WNOWAIT) return;
    if (event == WAIT_EVENT_STOPPED) child->stop_unreported = 0;
    else if (event == WAIT_EVENT_CONTINUED) child->continue_unreported = 0;
    else {
        child->reap_pending = 1;
        accounting_child_reaped(search->self, child);
        search->report->claimed = child;
    }
}

/* The first matching child with something to collect; -ECHILD when none matches, 1 when some match but none is ready. */
static int find_child_event(const child_search_t *search) {
    int matched = 0, found = 0;
    process_lock_acquire();
    for (linux_process_t *child = search->self->first_child; child && !found; child = child->next_sibling) {
        if (!child_matches(search->self, child, search->pid)) continue;
        matched = 1;
        wait_event_t event = child_event(child, search->options);
        if (event == WAIT_EVENT_NONE) continue;
        report_fill(search, child, event);
        event_consume(search, child, event);
        found = 1;
    }
    process_lock_release();
    return found ? 0 : matched ? 1 : -ECHILD;
}

/* Checked again once the waiter is queued, so a stop or continue that a lock-free kill reports meanwhile is not lost. */
static int child_search_ready(void *context) {
    child_search_t *search = context;
    search->found = find_child_event(search);
    return search->found <= 0;
}

static int64_t wait_for_child(child_search_t *search) {
    for (;;) {
        if (child_search_ready(search)) return search->found;
        if (search->options & WNOHANG) { search->report->event = WAIT_EVENT_NONE; return 0; }
        int result = linux_wait_queue_sleep_unless(&search->self->child_events, 0, child_search_ready, search);
        if (search->found <= 0) return search->found;
        if (result == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
}

/* The claimed zombie is reaped after the search, outside the process lock. */
static void report_finish(const child_report_t *report) {
    if (report->claimed) linux_process_release(report->claimed);
}

static int64_t sys_wait4(int32_t pid, uint64_t status_address, uint64_t options, uint64_t usage_address) {
    if (options & ~(uint64_t)(WNOHANG | WUNTRACED | WCONTINUED | __WNOTHREAD | __WALL | __WCLONE)) return -EINVAL;
    child_report_t report;
    child_search_t search = { linux_current_process(), pid, options | WEXITED, 1, &report, 0 };
    int64_t result = wait_for_child(&search);
    if (result < 0 || report.event == WAIT_EVENT_NONE) return result;
    report_finish(&report);
    /* As in Linux, the child is reaped even when the status or usage cannot be stored. */
    if (status_address && put_user(report.status, status_address) < 0) return -EFAULT;
    if (usage_address && copy_to_user(usage_address, &report.usage, sizeof(report.usage)) < 0) return -EFAULT;
    return report.pid;
}

static void waitid_information(siginfo_t *information, const child_report_t *report) {
    int32_t status = report->status;
    information->si_signo = SIGCHLD;
    information->fields.child.si_pid = report->pid;
    information->fields.child.si_uid = report->uid;
    if (report->event == WAIT_EVENT_STOPPED) {
        information->si_code = CLD_STOPPED;
        information->fields.child.si_status = report->stop_signal;
    } else if (report->event == WAIT_EVENT_CONTINUED) {
        information->si_code = CLD_CONTINUED;
        information->fields.child.si_status = SIGCONT;
    } else {
        information->si_code = (status & 0x7F) ? CLD_KILLED : CLD_EXITED;
        information->fields.child.si_status = (status & 0x7F) ? (status & 0x7F) : ((status >> 8) & 0xFF);
    }
}

static int64_t sys_waitid(uint32_t id_type, int32_t id, uint64_t information_address, uint64_t options) {
    if (!(options & (WEXITED | WUNTRACED | WCONTINUED)) || (options & ~(uint64_t)(WNOHANG | WEXITED | WUNTRACED | WCONTINUED | WNOWAIT | __WNOTHREAD | __WALL | __WCLONE)))
        return -EINVAL;
    int64_t pid = id_type == P_ALL ? -1 : id_type == P_PID ? id : id_type == P_PGID ? -id : 0;
    if (id_type > P_PGID) return -EINVAL;
    child_report_t report;
    child_search_t search = { linux_current_process(), pid, options, 0, &report, 0 };
    int64_t result = wait_for_child(&search);
    if (result < 0) return result;
    siginfo_t information;
    memory_set(&information, 0, sizeof(information));
    if (report.event != WAIT_EVENT_NONE) {
        waitid_information(&information, &report);
        report_finish(&report);
    }
    return information_address ? copy_to_user(information_address, &information, sizeof(information)) : 0;
}

/* ── Identity ────────────────────────────────────────────────────────── */

static int64_t sys_getpid(void)  { return linux_pid(linux_current_process()); }
static int64_t sys_gettid(void)  { return (int64_t)sched_current()->tid; }
/* Under the process lock: a reparenting changes the pointer, and the old parent may be reaped. */
static int64_t sys_getppid(void) {
    process_lock_acquire();
    linux_process_t *parent = linux_current_process()->parent;
    int32_t pid = parent ? linux_pid(parent) : 0;
    process_lock_release();
    return pid;
}
static int64_t sys_set_tid_address(uint64_t address) {
    linux_current_thread()->clear_child_tid = address;
    return (int64_t)sched_current()->tid;
}

/* 0xFFFFFFFF only queries; only ADDR_NO_RANDOMIZE has an effect (the next exec gets the fixed layout). */
static int64_t sys_personality(uint64_t persona) {
    linux_process_t *process = linux_current_process();
    uint32_t previous = process->execution_domain;
    if ((uint32_t)persona != PERSONALITY_QUERY) process->execution_domain = (uint32_t)persona;
    return previous;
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
        return put_user(sched_current()->fs_base, address);
    case ARCH_GET_GS:
        return put_user(sched_current()->gs_base, address);
    default:
        return -EINVAL;
    }
}

/* ── Process groups and sessions ─────────────────────────────────────── */

int linux_process_group_in_session(int32_t group, int32_t session) {
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table)
        if (!process->zombie && process->process_group == group && process->session == session) return 1;
    return 0;
}

/* Under the process lock: 0 when self may move target to group, else the errno. */
static int process_group_change_check(const linux_process_t *self, const linux_process_t *target, int32_t group) {
    if (!target) return -ESRCH;
    if (target->parent == self) {
        if (target->session != self->session) return -EPERM;
        if (target->executed) return -EACCES;
    } else if (target != self) {
        return -ESRCH;
    }
    if (target->session == linux_pid(target)) return -EPERM;
    if (group != linux_pid(target) && !linux_process_group_in_session(group, self->session)) return -EPERM;
    return 0;
}

/* Linux setpgid: the caller or a child that has not called execve, in the caller's session, never a session leader. */
static int64_t sys_setpgid(int32_t pid, int32_t group) {
    linux_process_t *self = linux_current_process();
    if (!pid) pid = linux_pid(self);
    if (!group) group = pid;
    if (group < 0) return -EINVAL;
    process_lock_acquire();
    linux_process_t *target = linux_process_find(pid);
    int result = process_group_change_check(self, target, group);
    if (result == 0) target->process_group = group;
    process_lock_release();
    return result;
}

/* The process group or session of pid (0 = the caller); the lookup and the read share one hold of the process lock. */
static int64_t process_identifier_of(int32_t pid, int session) {
    process_lock_acquire();
    linux_process_t *target = pid ? linux_process_find(pid) : linux_current_process();
    int64_t result = !target ? -ESRCH : session ? target->session : target->process_group;
    process_lock_release();
    return result;
}

static int64_t sys_getpgid(int32_t pid) { return process_identifier_of(pid, 0); }

static int64_t sys_getpgrp(void) { return __atomic_load_n(&linux_current_process()->process_group, __ATOMIC_RELAXED); }

/* The new session drops the controlling terminal in the same hold of the process lock. */
static int64_t sys_setsid(void) {
    linux_process_t *self = linux_current_process();
    int32_t pid = linux_pid(self);
    process_lock_acquire();
    int64_t result = self->process_group == pid ? -EPERM : pid;
    if (result > 0) {
        self->session = self->process_group = pid;
        terminal_process_session_started(self);
    }
    process_lock_release();
    return result;
}

static int64_t sys_getsid(int32_t pid) { return process_identifier_of(pid, 1); }

/* ── Misc process state ──────────────────────────────────────────────── */

/* Atomic: threads of one process may call it at once without the kernel lock. */
static int64_t sys_umask(uint64_t mask) {
    return __atomic_exchange_n(&linux_current_process()->umask, (uint32_t)mask & 0777, __ATOMIC_RELAXED);
}

/* A snapshot under the process lock, copied out after it. */
static int64_t command_name_copy_out(linux_process_t *process, uint64_t address) {
    char name[COMMAND_NAME_LENGTH];
    process_lock_acquire();
    memory_copy(name, process->command_name, COMMAND_NAME_LENGTH);
    process_lock_release();
    return copy_to_user(address, name, COMMAND_NAME_LENGTH);
}

/* Five arguments: read from the trap frame and passed on as one struct. Every option changes only the caller's own state. */
static int64_t sys_prctl(void) {
    const trap_frame_t *frame = linux_current_frame();
    prctl_arguments_t arguments = { frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8 };
    linux_process_t *self = linux_current_process();
    uint64_t option = arguments.option, argument = arguments.argument2;
    if (option == PR_SET_NAME) {
        char name[COMMAND_NAME_LENGTH] = { 0 };   /* zero padding, like Linux set_task_comm */
        if (copy_string_from_user(name, argument, COMMAND_NAME_LENGTH - 1) < 0) return -EFAULT;
        process_lock_acquire();
        memory_copy(self->command_name, name, COMMAND_NAME_LENGTH);
        process_lock_release();
        return 0;
    }
    if (option == PR_GET_NAME) return command_name_copy_out(self, argument);
    if (option == PR_SET_CHILD_SUBREAPER) {   /* new_reaper reads it under the process lock */
        process_lock_acquire();
        self->child_subreaper = argument != 0;
        process_lock_release();
        return 0;
    }
    if (option == PR_GET_CHILD_SUBREAPER) return put_user((int32_t)self->child_subreaper, argument);
    if (option == PR_OCARINA_SET_NO_NETWORK) {   // like PR_SET_NO_NEW_PRIVS: the only value is 1, and it cannot be undone
        if (argument != 1) return -EINVAL;
        self->no_network = 1;
        return 0;
    }
    if (option == PR_OCARINA_GET_NO_NETWORK) return self->no_network;
    return linux_credentials_prctl(&arguments);
}

static int64_t sys_getrusage(int64_t who, uint64_t usage_address) {
    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) return -EINVAL;
    linux_thread_t *thread = linux_current_thread();
    linux_process_t *process = thread->process;
    accounting_totals_t totals;
    uint64_t peak_resident_pages;
    process_lock_acquire();   /* the thread list and the reaped-children totals */
    if (who == RUSAGE_THREAD) {
        accounting_thread(thread, &totals);
        peak_resident_pages = accounting_peak_resident_pages(process);
    } else if (who == RUSAGE_CHILDREN) {
        totals = process->children;
        peak_resident_pages = process->children_peak_resident_pages;
    } else {
        accounting_process(process, &totals);
        peak_resident_pages = accounting_peak_resident_pages(process);
    }
    process_lock_release();
    struct rusage usage;
    rusage_fill(&usage, &totals, peak_resident_pages);
    return copy_to_user(usage_address, &usage, sizeof(usage));
}

static int64_t sys_times(uint64_t times_address) {
    linux_process_t *process = linux_current_process();
    accounting_totals_t own;
    process_lock_acquire();
    accounting_process(process, &own);
    struct tms times = {
        .tms_utime  = (int64_t)accounting_clock_ticks(own.user_nanoseconds),
        .tms_stime  = (int64_t)accounting_clock_ticks(own.system_nanoseconds),
        .tms_cutime = (int64_t)accounting_clock_ticks(process->children.user_nanoseconds),
        .tms_cstime = (int64_t)accounting_clock_ticks(process->children.system_nanoseconds),
    };
    process_lock_release();
    if (times_address && copy_to_user(times_address, &times, sizeof(times)) < 0) return -EFAULT;
    return (int64_t)accounting_clock_ticks(linux_monotonic_nanoseconds());
}

void linux_register_process_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 39,  sys_getpid);
    SYSCALL(table, 56,  sys_clone);
    SYSCALL(table, 57,  sys_fork);
    SYSCALL(table, 58,  sys_vfork);
    SYSCALL(table, 59,  sys_execve);
    SYSCALL(table, 60,  sys_exit);
    SYSCALL(table, 61,  sys_wait4);
    SYSCALL(table, 95,  sys_umask);
    SYSCALL(table, 98,  sys_getrusage);
    SYSCALL(table, 100, sys_times);
    SYSCALL(table, 109, sys_setpgid);
    SYSCALL(table, 110, sys_getppid);
    SYSCALL(table, 111, sys_getpgrp);
    SYSCALL(table, 112, sys_setsid);
    SYSCALL(table, 121, sys_getpgid);
    SYSCALL(table, 124, sys_getsid);
    SYSCALL(table, 135, sys_personality);
    SYSCALL(table, 157, sys_prctl);
    SYSCALL(table, 158, sys_arch_prctl);
    SYSCALL(table, 186, sys_gettid);
    SYSCALL(table, 218, sys_set_tid_address);
    SYSCALL(table, 231, sys_exit_group);
    SYSCALL(table, 247, sys_waitid);
    SYSCALL(table, 322, sys_execveat);
    SYSCALL(table, 435, sys_clone3);
}
