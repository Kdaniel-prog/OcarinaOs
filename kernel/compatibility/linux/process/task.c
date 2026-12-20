#include "task.h"
#include "process_lock.h"
#include "compatibility/linux/io_uring/io_uring.h"
#include "compatibility/linux/memory/reclaim/out_of_memory.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "compatibility/linux/signal/signalfd/signalfd.h"
#include "compatibility/linux/terminal/terminal.h"
#include "compatibility/linux/process/credentials/user_counts.h"
#include "hal/platform/serial.h"
#include "sched/sched.h"
#include "vfs/vfs_lock.h"
#include "hal/platform/time/system_timer.h"
#include "mm/heap/heap.h"
#include "vfs/cache/dentry.h"
#include <stddef.h>

#define DEFAULT_UMASK 022

static linux_process_t *process_table;   /* doubly linked, newest first: O(1) unlink when a process is reaped */
static linux_process_t *process_table_oldest;   /* its last element: /proc lists processes by ascending PID from here */
static linux_process_t *init_process;
static uint64_t processes_created;   /* forks and the first process: "processes" of /proc/stat */

/* ── Small helpers shared by the Linux personality ───────────────────── */

uint64_t string_length(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    return length;
}

int string_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

void string_copy(char *destination, const char *source, uint64_t capacity) {
    uint64_t index = 0;
    while (source[index] && index + 1 < capacity) { destination[index] = source[index]; index++; }
    destination[index] = '\0';
}

linux_thread_t *linux_current_thread(void) {
    thread_t *thread = sched_current();
    return thread ? thread->linux_thread : NULL;
}

linux_process_t *linux_current_process(void) {
    linux_thread_t *thread = linux_current_thread();
    return thread ? thread->process : NULL;
}

trap_frame_t *linux_current_frame(void) {
    return (trap_frame_t *)(sched_current()->kernel_stack - sizeof(trap_frame_t));
}

int32_t linux_pid(const linux_process_t *process) { return (int32_t)process->process->pid; }

linux_process_t *linux_process_table(void) { return process_table; }

uint64_t linux_processes_created(void) { return processes_created; }

linux_process_t *linux_init_process(void) { return init_process; }

const credentials_t *linux_process_credentials(linux_process_t *process) {
    const credentials_t *any = NULL;
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        if (thread->state == THREAD_DEAD) continue;
        if (thread->tid == process->process->pid) return thread->linux_thread->credentials;
        if (!any) any = thread->linux_thread->credentials;
    }
    return any;
}

int linux_may_signal(linux_process_t *target) {
    const credentials_t *sender = current_credentials();
    const credentials_t *receiver = linux_process_credentials(target);
    if (!receiver) return 1;
    return sender->euid == receiver->suid || sender->euid == receiver->uid ||
           sender->uid == receiver->suid || sender->uid == receiver->uid || credentials_capable(sender, CAP_KILL);
}

/* Linux: root and CAP_SYS_RESOURCE or CAP_SYS_ADMIN are not bound by RLIMIT_NPROC. */
static int threads_unlimited(const credentials_t *credentials) {
    return credentials->uid == 0 || credentials_capable(credentials, CAP_SYS_RESOURCE) || credentials_capable(credentials, CAP_SYS_ADMIN);
}

int linux_process_limit_check(const credentials_t *credentials, const linux_process_t *process) {
    if (threads_unlimited(credentials)) return 0;
    return user_threads_at_least(credentials->uid, process->resource_limits[RLIMIT_NPROC].rlim_cur) ? -EAGAIN : 0;
}

/* A setuid moves the thread to the new user's count (Linux set_user) and may leave it over that user's limit. */
static void thread_charge_move(linux_thread_t *thread) {
    const credentials_t *credentials = thread->credentials;
    if (credentials->uid == thread->charged_uid || user_threads_charge(credentials->uid) < 0) return;
    user_threads_uncharge(thread->charged_uid);
    thread->charged_uid = credentials->uid;
    thread->nproc_exceeded = !threads_unlimited(credentials) &&
        user_threads_at_least(credentials->uid, thread->process->resource_limits[RLIMIT_NPROC].rlim_cur + 1);
}

int linux_exec_limit_check(void) {
    linux_thread_t *thread = linux_current_thread();
    if (!thread->nproc_exceeded) return 0;
    if (user_threads_at_least(thread->charged_uid, thread->process->resource_limits[RLIMIT_NPROC].rlim_cur + 1)) return -EAGAIN;
    thread->nproc_exceeded = 0;
    return 0;
}

credentials_t *linux_thread_credentials_swap(linux_thread_t *thread, credentials_t *credentials) {
    process_lock_acquire();
    credentials_t *previous = thread->credentials;
    thread->credentials = credentials;
    process_lock_release();
    return previous;
}

void linux_credentials_commit(credentials_t *credentials) {
    linux_thread_t *thread = linux_current_thread();
    credentials_put(linux_thread_credentials_swap(thread, credentials));
    thread_charge_move(thread);
    linux_process_apply_memory_limits(thread->process);   /* root is not bound by RLIMIT_MEMLOCK */
}

linux_process_t *linux_process_find_any(int32_t pid) {
    process_t *process = pid > 0 ? process_find_by_id((uint64_t)pid) : NULL;
    return process && process->personality == PERSONALITY_LINUX ? process->pdata.linux : NULL;
}

linux_process_t *linux_process_after(int32_t pid) {
    linux_process_t *anchor = linux_process_find_any(pid);
    if (anchor) return anchor->previous_in_table;
    linux_process_t *candidate = process_table_oldest;
    while (candidate && linux_pid(candidate) <= pid) candidate = candidate->previous_in_table;
    return candidate;
}

linux_process_t *linux_process_find(int32_t pid) {
    process_t *process = pid > 0 ? process_find_by_id((uint64_t)pid) : NULL;
    if (!process || process->personality != PERSONALITY_LINUX) return NULL;
    linux_process_t *linux = process->pdata.linux;
    return linux && !linux->zombie ? linux : NULL;
}

linux_thread_t *linux_thread_find(int32_t tid) {
    thread_t *thread = tid > 0 ? thread_find_by_id((uint64_t)tid) : NULL;
    if (!thread || thread->state == THREAD_DEAD || !thread->linux_thread) return NULL;
    return thread->linux_thread->process->zombie ? NULL : thread->linux_thread;
}

int linux_copy_path_from_user(char *destination, uint64_t user_path) {
    int64_t length = copy_string_from_user(destination, user_path, VFS_PATH_MAX);
    if (length < 0) return (int)length;
    if (length == VFS_PATH_MAX) return -ENAMETOOLONG;
    return length ? 0 : -ENOENT;
}

int linux_resolve_path(int dirfd, uint64_t user_path, char *out) {
    char path[VFS_PATH_MAX];
    int copied = linux_copy_path_from_user(path, user_path);
    if (copied < 0) return copied;
    linux_process_t *process = linux_current_process();
    if (path[0] == '/' || dirfd == AT_FDCWD) {
        vfs_lock_acquire();
        int appended = vfs_path_append(process->current_directory, path, out);
        vfs_lock_release();
        return appended;
    }
    open_file_t *directory = fd_get_current_reference(dirfd);
    if (!directory) return -EBADF;
    char *base = kmalloc(VFS_PATH_MAX);
    int result = !directory->dentry || directory->type != VFS_TYPE_DIR ? -ENOTDIR : !base ? -ENOMEM : open_file_path(directory, base, VFS_PATH_MAX);
    if (result == 0) result = vfs_path_append(base, path, out);
    kfree(base);
    open_file_release(directory);
    return result;
}

/* ── Creation ────────────────────────────────────────────────────────── */

/* No credentials yet (the kernel-started init before its first thread) means root. */
static int process_may_lock_memory(linux_process_t *process) {
    const credentials_t *credentials = linux_process_credentials(process);
    return !credentials || credentials_capable(credentials, CAP_IPC_LOCK);
}

address_space_t *linux_process_address_space_hold(linux_process_t *process) {
    process_lock_acquire();
    address_space_t *space = process->zombie ? NULL : process->address_space;
    if (space) address_space_retain(space);
    process_lock_release();
    return space;
}

/* The limits and credentials are read under the process lock; faults read the space's copy under the space lock. The
   space is held by a reference, because another process's execve may replace it meanwhile (prlimit). */
void linux_process_apply_memory_limits(linux_process_t *process) {
    process_lock_acquire();
    address_space_t *space = linux_process_address_space_hold(process);
    address_space_limits_t limits = {
        .stack = process->resource_limits[RLIMIT_STACK].rlim_cur,
        .data = process->resource_limits[RLIMIT_DATA].rlim_cur,
        .total = process->resource_limits[RLIMIT_AS].rlim_cur,
        .locked = process_may_lock_memory(process) ? RLIM_INFINITY : process->resource_limits[RLIMIT_MEMLOCK].rlim_cur,
    };
    process_lock_release();
    if (!space) return;
    address_space_exclusive_acquire(space);
    space->limits = limits;
    address_space_exclusive_release(space);
    address_space_release(space);
}

/* Under the process lock: a sibling thread may call setsid, setpgid, prlimit or PR_SET_NAME meanwhile. */
static void inherit_process_state(linux_process_t *child, const linux_process_t *parent) {
    process_lock_acquire();
    child->process_group    = parent->process_group;
    child->session          = parent->session;
    child->execution_domain = __atomic_load_n(&parent->execution_domain, __ATOMIC_RELAXED);
    child->no_network       = parent->no_network;
    memory_copy(child->resource_limits, parent->resource_limits, sizeof(child->resource_limits));
    child->oom_score_adjust = parent->oom_score_adjust;
    memory_copy(child->command_name, parent->command_name, sizeof(child->command_name));
    process_lock_release();
}

linux_process_t *linux_process_create(linux_process_t *parent) {
    process_t *process = parent ? process_create(PERSONALITY_LINUX) : process_create_init(PERSONALITY_LINUX);
    if (!process) return NULL;
    linux_process_t *linux = kmalloc(sizeof(linux_process_t));
    if (!linux) { process_release(process); return NULL; }
    memory_set(linux, 0, sizeof(linux_process_t));
    linux->process = process;
    linux->reference_count = 1;
    linux->parent = parent;
    if (parent) {
        inherit_process_state(linux, parent);
        terminal_process_forked(linux, parent);
        linux->umask          = __atomic_load_n(&parent->umask, __ATOMIC_RELAXED);
        vfs_lock_acquire();   /* chdir in a sibling thread swaps the cwd under it */
        string_copy(linux->current_directory, parent->current_directory, VFS_PATH_MAX);
        linux->working_directory = parent->working_directory;
        if (linux->working_directory) dentry_retain(linux->working_directory);
        vfs_lock_release();
        string_copy(linux->executable_path, parent->executable_path, VFS_PATH_MAX);
    } else {
        linux->process_group  = linux_pid(linux);
        linux->session        = linux_pid(linux);
        namespace_process_initial(linux);
        linux->umask          = DEFAULT_UMASK;
        linux_resource_limits_default(linux->resource_limits);
        string_copy(linux->current_directory, "/", VFS_PATH_MAX);
    }
    linux->start_nanoseconds = system_timer_nanoseconds();
    return linux;
}

/* Lock-free senders walk the table and the tree, so a process appears there only once its signal state is set up. */
void linux_process_publish(linux_process_t *process, int share_parent) {
    process_lock_acquire();
    process->process->pdata.linux = process;
    if (share_parent && process->parent->parent) process->parent = process->parent->parent;
    if (process->parent) {
        process->next_sibling        = process->parent->first_child;
        process->parent->first_child = process;
    }
    processes_created++;
    process->next_in_table = process_table;
    if (process_table) process_table->previous_in_table = process;
    else process_table_oldest = process;
    process_table = process;
    process_lock_release();
}

/* First code a new Linux thread runs: deliver pending signals, then enter user mode. */
static void linux_thread_start(void) {
    trap_frame_t *frame = linux_current_frame();
    linux_return_to_user(frame);
    __asm__ volatile ("mov %0, %%rsp\n\tjmp trap_return" :: "r"(frame) : "memory");
    __builtin_unreachable();
}

/* Under the process lock: a thread that exit_group or execve has killed must not add threads they would miss (Linux copy_process). */
static int thread_creation_refused(const linux_process_t *process, const linux_thread_t *creator) {
    return creator && creator->process == process && (process->group_exiting || creator->killed);
}

/* A thread that was never attached: thread_destroy finds it in no list. */
static void thread_discard(linux_thread_t *linux) {
    futex_release_pi_states(linux, 1);   /* a guessed TID in a PI word may have found it already */
    credentials_put(linux->credentials);
    user_threads_uncharge(linux->charged_uid);
    thread_destroy(linux->thread);
    kfree(linux);
}

linux_thread_t *linux_thread_create(linux_process_t *process, const trap_frame_t *frame, credentials_t *credentials,
                                    const linux_thread_t *creator) {
    if (user_threads_charge(credentials->uid) < 0) return NULL;
    linux_thread_t *linux = kmalloc(sizeof(linux_thread_t));
    thread_t *thread = linux ? thread_allocate(process->process, linux_thread_start) : NULL;
    if (!thread) { kfree(linux); user_threads_uncharge(credentials->uid); return NULL; }
    memory_set(linux, 0, sizeof(linux_thread_t));
    linux->charged_uid = credentials->uid;
    thread->starts_without_kernel_lock = 1;
    linux->thread  = thread;
    linux->process = process;
    linux->alternate_stack.ss_flags = SS_DISABLE;
    linux->credentials = credentials_get(credentials);
    if (creator) linux->blocked_signals = creator->blocked_signals;   /* senders see the mask from the first moment */
    thread->linux_thread = linux;

    /* Kernel stack: the user trap frame at the top, the scheduler's start frame right below it. */
    trap_frame_t *saved = (trap_frame_t *)(thread->kernel_stack - sizeof(trap_frame_t));
    *saved = *frame;
    sched_prepare_thread_context(thread, (uint8_t *)saved, linux_thread_start);
    process_lock_acquire();
    int refused = thread_creation_refused(process, creator);
    if (!refused) {
        thread_attach(thread);
        process->live_threads++;
        process->reference_count++;
    }
    process_lock_release();
    if (refused) { thread_discard(linux); return NULL; }
    cgroup_thread_attach(process, thread);
    return linux;
}

/* ── Teardown ────────────────────────────────────────────────────────── */

static void unlink_child(linux_process_t *process) {
    if (!process->parent) return;
    linux_process_t **link = &process->parent->first_child;
    while (*link && *link != process) link = &(*link)->next_sibling;
    if (*link) *link = process->next_sibling;
    process->parent = NULL;
}

static void table_unlink(linux_process_t *process) {
    if (process == process_table_oldest) process_table_oldest = process->previous_in_table;
    if (process->previous_in_table) process->previous_in_table->next_in_table = process->next_in_table;
    else if (process_table == process) process_table = process->next_in_table;
    if (process->next_in_table) process->next_in_table->previous_in_table = process->previous_in_table;
    process->next_in_table = process->previous_in_table = NULL;
}

/* Under the process lock, which other processes read the pointer under (wait4's accounting, prlimit). */
static address_space_t *address_space_detach(linux_process_t *process) {
    address_space_t *space = process->address_space;
    if (!space) return NULL;
    accounting_space_detached(process, space);
    process->address_space = NULL;
    process->process->pagemap = kernel_pagemap;
    return space;
}

static void address_space_drop(linux_process_t *process, address_space_t *space) {
    if (!space) return;
    address_space_release(space);
    linux_out_of_memory_address_space_released(process);
}

/* Lock-free calls take the table under files_lock, so it leaves the process there before its release. */
static void process_files_release(linux_process_t *process) {
    uint64_t flags = spinlock_acquire_save(&process->files_lock);
    fd_table_t *files = process->files;
    process->files = NULL;
    spinlock_release_restore(&process->files_lock, flags);
    if (files) fd_table_release(files);
}

void linux_process_hold(linux_process_t *process) {
    process_lock_acquire();
    process->reference_count++;
    process_lock_release();
}

/* The last reference unpublishes the process; process_lock_release destroys it after unlocking. */
void linux_process_put(linux_process_t *process) {
    process_lock_acquire();
    if (--process->reference_count == 0) {
        process_unpublish(process->process);
        process_lock_defer_destroy(process);
    }
    process_lock_release();
}

void linux_process_destroy(linux_process_t *process) {
    signal_pending_clear(&process->shared_pending);
    process_files_release(process);
    dentry_release(process->working_directory);
    signalfd_process_released(process);
    address_space_drop(process, address_space_detach(process));   /* nobody can find the process any more */
    if (process->signal_handlers) signal_handlers_release(process->signal_handlers);
    cgroup_process_release(process);
    process_release(process->process);
    kfree(process);
}

void linux_process_release(linux_process_t *process) {
    terminal_process_released(process);
    namespace_process_exited(process);
    cgroup_process_reap(process);
    process_lock_acquire();
    unlink_child(process);
    table_unlink(process);
    process_unpublish(process->process);   /* the PID goes at the reap even while threads are still released (Linux __unhash_process) */
    process_lock_release();
    linux_process_put(process);
}

/* No CPU runs the thread or has its page map loaded any more; the last thread takes the address space with it. */
void linux_thread_release(thread_t *thread) {
    linux_process_t *process = thread->linux_thread->process;
    process_lock_acquire();
    signal_pending_clear(&thread->linux_thread->pending);
    accounting_thread_released(process, thread->linux_thread);
    credentials_put(thread->linux_thread->credentials);
    kfree(thread->linux_thread);
    thread_destroy(thread);
    address_space_t *space = process->process->threads ? NULL : address_space_detach(process);
    process_lock_release();
    address_space_drop(process, space);
    linux_wait_queue_wake_all(&process->thread_released);
    linux_process_put(process);
}

/* execve and the exit may race in two threads of the child: the exchange wakes the parent once. */
void linux_release_vfork_parent(linux_process_t *process) {
    if (__atomic_exchange_n(&process->vfork_done, 1, __ATOMIC_ACQ_REL)) return;
    linux_wait_queue_wake_all(&process->vfork_waiters);
}

/* Under the process lock: wait4 skips the queued zombie from now on, so its parent may be woken before the reap. */
static void reap_queue(linux_process_t *process, linux_process_t **queue) {
    process->reap_pending = 1;
    process->reap_next = *queue;
    *queue = process;
}

/* After unlocking, since the reap takes locks ranked before the process lock (Linux release_task with autoreap). */
static void reap_queued(linux_process_t *queue) {
    while (queue) {
        linux_process_t *process = queue;
        queue = process->reap_next;
        linux_process_release(process);
    }
}

/* Under the process lock: SIGCHLD and a wait4 wake-up for the parent, or the zombie is queued when nobody waits. */
static void notify_parent(linux_process_t *process, linux_process_t **reap) {
    linux_process_t *parent = process->parent;
    process->exit_notified = 1;
    if (!parent) { reap_queue(process, reap); return; }
    struct kernel_sigaction *action = &parent->signal_handlers->actions[SIGCHLD - 1];
    if (process->exit_signal == SIGCHLD &&
        (action->sa_handler == SIG_IGN || (action->sa_flags & SA_NOCLDWAIT))) {
        reap_queue(process, reap);
        linux_wait_queue_wake_all(&parent->child_events);
        return;
    }
    if (process->exit_signal) {
        int32_t status = process->wait_status;
        signal_information_t information = {
            .code       = (status & 0x7F) ? CLD_KILLED : CLD_EXITED,
            .sender_pid = linux_pid(process),
            .sender_uid = process->exit_uid,
            .status     = (status & 0x7F) ? (status & 0x7F) : ((status >> 8) & 0xFF),
        };
        signal_send_process(parent, process->exit_signal, &information);
    }
    linux_wait_queue_wake_all(&parent->child_events);
}

/* Linux find_new_reaper: the closest living subreaper ancestor, else init. */
static linux_process_t *new_reaper(linux_process_t *process) {
    for (linux_process_t *ancestor = process->parent; ancestor; ancestor = ancestor->parent)
        if (ancestor->child_subreaper && !ancestor->zombie && ancestor->live_threads > 0) return ancestor;
    return init_process;
}

/* Linux reparent_leader: the new parent waits for the child, and an orphan that already exited is reported to it. */
static int reparent_children(linux_process_t *process, linux_process_t **reap) {
    linux_process_t *reaper = new_reaper(process);
    int count = 0;
    for (linux_process_t *child = process->first_child; child; count++) {
        linux_process_t *following = child->next_sibling;
        child->parent       = reaper;
        child->next_sibling = reaper->first_child;
        reaper->first_child = child;
        child->exit_signal  = SIGCHLD;
        if (child->exit_notified && !child->reap_pending) notify_parent(child, reap);   /* an exiting one notifies itself */
        child = following;
    }
    process->first_child = NULL;
    return count;
}

static void __attribute__((noreturn)) init_exited(int32_t wait_status) {
    serial_puts("[init] PID 1 exited with status 0x");
    serial_put_hex((uint32_t)wait_status, 8);
    serial_puts(": kernel panic\n");
    for (;;) __asm__ volatile ("cli; hlt");
}

/* The address space stays until the reaper frees the last thread: a CPU may still run on it until then. */
static void process_finish(linux_process_t *process, int32_t wait_status) {
    if (process == init_process) init_exited(wait_status);
    process->exit_uid = current_credentials()->uid;
    io_uring_task_cancel(process);
    process_files_release(process);
    dentry_release(process->working_directory);
    process->working_directory = NULL;
    linux_process_t *reap = NULL;
    process_lock_acquire();
    int orphan_count = reparent_children(process, &reap);
    linux_process_t *first_orphan = orphan_count ? new_reaper(process)->first_child : NULL;
    process->wait_status = wait_status;
    process->zombie      = 1;
    signal_process_exited(process, first_orphan, orphan_count);
    process_lock_release();
    terminal_process_exited(process);
    namespace_process_exited(process);
    cgroup_process_exit(process);
    linux_release_vfork_parent(process);
    process_lock_acquire();
    notify_parent(process, &reap);
    process_lock_release();
    reap_queued(reap);
}

/* Linux mm_release at exit and exec: robust locks get OWNER_DIED, clear_child_tid is zeroed if anyone shares the memory. */
void linux_thread_release_user_memory(linux_thread_t *thread, int thread_exits) {
    linux_process_t *process = thread->process;
    uint64_t clear_child_tid = thread->clear_child_tid;
    thread->clear_child_tid = 0;
    if (process->address_space) futex_release_robust_list(thread, (int32_t)thread->thread->tid);
    futex_release_pi_states(thread, thread_exits);
    if (!process->address_space) return;
    if (!clear_child_tid || (process->live_threads <= 1 && !address_space_shared_by_others(process->address_space))) return;
    if (put_user((int32_t)0, clear_child_tid) == 0) futex_wake_address(clear_child_tid, 1);
}

void linux_thread_exit(int32_t wait_status) {
    linux_thread_t *self = linux_current_thread();
    linux_process_t *process = self->process;
    linux_thread_release_user_memory(self, 1);
    user_threads_uncharge(self->charged_uid);
    process_lock_acquire();
    int last = --process->live_threads == 0;
    process_lock_release();
    if (last)
        process_finish(process, process->group_exiting ? process->group_exit_status : wait_status);
    else
        cgroup_task_uncharge(process);   /* the last thread counts until the zombie is reaped, as in Linux */
    thread_exit();
    __builtin_unreachable();
}

void linux_group_exit(int32_t wait_status) {
    linux_thread_t *self = linux_current_thread();
    linux_process_t *process = self->process;
    process_lock_acquire();
    if (!process->group_exiting) {
        process->group_exiting     = 1;
        process->group_exit_status = wait_status;
    }
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        linux_thread_t *other = thread->linux_thread;
        if (other == self || thread->state == THREAD_DEAD) continue;
        other->killed = 1;
        linux_thread_kick(thread);
    }
    process_lock_release();
    linux_thread_exit(process->group_exit_status);
}

int linux_start_init(const char *path) {
    static const char *const environment[] = { "HOME=/", "TERM=linux", NULL };
    const char *const arguments[] = { path, NULL };
    linux_process_t *process = linux_process_create(NULL);
    if (!process) return -ENOMEM;
    process->files           = fd_table_create();
    process->signal_handlers = signal_handlers_copy(NULL);
    process->address_space   = address_space_create(process->process->pagemap);
    linux_process_apply_memory_limits(process);
    cgroup_process_create(process, NULL);
    if (!process->files || !process->signal_handlers || !process->address_space) {
        linux_process_release(process);
        return -ENOMEM;
    }
    linux_process_publish(process, 0);
    trap_frame_t frame;
    memory_set(&frame, 0, sizeof(frame));
    int64_t result = linux_exec(process, path, arguments, environment, &frame);
    credentials_t *root = credentials_create_root();
    if (result >= 0 && cgroup_task_charge(process) < 0) { credentials_put(root); linux_process_release(process); return -EAGAIN; }
    linux_thread_t *thread = result < 0 || !root ? NULL : linux_thread_create(process, &frame, root, NULL);
    credentials_put(root);
    if (!thread) {
        if (result >= 0) cgroup_task_uncharge(process);
        linux_process_release(process);
        return result < 0 ? (int)result : -ENOMEM;
    }
    process->unkillable = 1;
    init_process = process;
    sched_add_thread(thread->thread);
    return 0;
}
