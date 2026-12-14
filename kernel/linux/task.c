#include "task.h"
#include "out_of_memory.h"
#include "platform/serial.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/mm/heap.h"
#include <stddef.h>

#define DEFAULT_UMASK 022
#define DEFAULT_STACK_LIMIT (8ULL * 1024 * 1024)
#define DEFAULT_LOCKED_MEMORY_LIMIT (8ULL * 1024 * 1024)   /* Linux MLOCK_LIMIT since 5.16 */

static linux_process_t *process_table;   /* doubly linked: O(1) unlink when a process is reaped */

/* ── Small helpers shared by the Linux personality ───────────────────── */

void memory_copy(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    for (uint64_t index = 0; index < length; index++) to[index] = from[index];
}

void memory_set(void *destination, uint8_t value, uint64_t length) {
    uint8_t *to = destination;
    for (uint64_t index = 0; index < length; index++) to[index] = value;
}

uint64_t string_length(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    return length;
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
    if (path[0] == '/' || dirfd == AT_FDCWD) return vfs_path_append(process->current_directory, path, out);
    open_file_t *directory = fd_get(process->files, dirfd);
    if (!directory) return -EBADF;
    if (!directory->dentry || directory->type != VFS_TYPE_DIR) return -ENOTDIR;
    char *base = kmalloc(VFS_PATH_MAX);
    if (!base) return -ENOMEM;
    int result = open_file_path(directory, base, VFS_PATH_MAX);
    if (result == 0) result = vfs_path_append(base, path, out);
    kfree(base);
    return result;
}

/* ── Creation ────────────────────────────────────────────────────────── */

/* Linux defaults: 8 MiB stack (soft), 8 MiB locked memory, descriptors up to the table size, the rest unlimited. */
static void resource_limits_default(struct rlimit *limits) {
    for (int resource = 0; resource < RLIM_NLIMITS; resource++)
        limits[resource] = (struct rlimit){ RLIM_INFINITY, RLIM_INFINITY };
    limits[RLIMIT_STACK].rlim_cur = DEFAULT_STACK_LIMIT;
    limits[RLIMIT_MEMLOCK] = (struct rlimit){ DEFAULT_LOCKED_MEMORY_LIMIT, DEFAULT_LOCKED_MEMORY_LIMIT };
    limits[RLIMIT_NOFILE] = (struct rlimit){ FD_MAX, FD_MAX };
}

void linux_process_apply_memory_limits(linux_process_t *process) {
    if (!process->address_space) return;
    address_space_limits_t limits = {
        .stack = process->resource_limits[RLIMIT_STACK].rlim_cur,
        .data = process->resource_limits[RLIMIT_DATA].rlim_cur,
        .total = process->resource_limits[RLIMIT_AS].rlim_cur,
        .locked = process->uid == 0 ? RLIM_INFINITY : process->resource_limits[RLIMIT_MEMLOCK].rlim_cur,   /* CAP_IPC_LOCK */
    };
    process->address_space->limits = limits;
}

linux_process_t *linux_process_create(linux_process_t *parent) {
    process_t *process = process_create(PERSONALITY_LINUX);
    if (!process) return NULL;
    linux_process_t *linux = kmalloc(sizeof(linux_process_t));
    if (!linux) { process_release(process); return NULL; }
    memory_set(linux, 0, sizeof(linux_process_t));
    linux->process = process;
    linux->reference_count = 1;
    process->pdata.linux = linux;
    linux->parent = parent;
    if (parent) {
        linux->next_sibling   = parent->first_child;
        parent->first_child   = linux;
        linux->process_group  = parent->process_group;
        linux->session        = parent->session;
        linux->umask          = parent->umask;
        linux->execution_domain = parent->execution_domain;
        linux->uid            = parent->uid;
        linux->gid            = parent->gid;
        memory_copy(linux->resource_limits, parent->resource_limits, sizeof(linux->resource_limits));
        linux->oom_score_adjust = parent->oom_score_adjust;
        memory_copy(linux->command_name, parent->command_name, sizeof(linux->command_name));
        string_copy(linux->current_directory, parent->current_directory, VFS_PATH_MAX);
        string_copy(linux->executable_path, parent->executable_path, VFS_PATH_MAX);
    } else {
        linux->process_group  = linux_pid(linux);
        linux->session        = linux_pid(linux);
        linux->umask          = DEFAULT_UMASK;
        resource_limits_default(linux->resource_limits);
        string_copy(linux->current_directory, "/", VFS_PATH_MAX);
    }
    linux->next_in_table = process_table;
    if (process_table) process_table->previous_in_table = linux;
    process_table = linux;
    return linux;
}

/* First code a new Linux thread runs: deliver pending signals, then enter user mode. */
static void linux_thread_start(void) {
    trap_frame_t *frame = linux_current_frame();
    linux_return_to_user(frame);
    __asm__ volatile ("mov %0, %%rsp\n\tjmp trap_return" :: "r"(frame) : "memory");
    __builtin_unreachable();
}

linux_thread_t *linux_thread_create(linux_process_t *process, const trap_frame_t *frame) {
    linux_thread_t *linux = kmalloc(sizeof(linux_thread_t));
    if (!linux) return NULL;
    thread_t *thread = thread_create(process->process, linux_thread_start);
    if (!thread) { kfree(linux); return NULL; }
    memory_set(linux, 0, sizeof(linux_thread_t));
    linux->thread  = thread;
    linux->process = process;
    linux->alternate_stack.ss_flags = SS_DISABLE;
    thread->linux_thread = linux;

    /* Kernel stack: the user trap frame at the top, the scheduler's start frame right below it. */
    trap_frame_t *saved = (trap_frame_t *)(thread->kernel_stack - sizeof(trap_frame_t));
    *saved = *frame;
    sched_prepare_thread_context(thread, (uint8_t *)saved, linux_thread_start);
    process->live_threads++;
    process->reference_count++;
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
    if (process->previous_in_table) process->previous_in_table->next_in_table = process->next_in_table;
    else if (process_table == process) process_table = process->next_in_table;
    if (process->next_in_table) process->next_in_table->previous_in_table = process->previous_in_table;
    process->next_in_table = process->previous_in_table = NULL;
}

static void release_address_space(linux_process_t *process) {
    if (!process->address_space) return;
    address_space_release(process->address_space);
    process->address_space = NULL;
    process->process->pagemap = kernel_pagemap;
    linux_out_of_memory_address_space_released(process);
}

static void process_put(linux_process_t *process) {
    if (--process->reference_count > 0) return;
    signal_pending_clear(&process->shared_pending, process);
    if (process->files) fd_table_release(process->files);
    release_address_space(process);
    if (process->signal_handlers) signal_handlers_release(process->signal_handlers);
    process_release(process->process);
    kfree(process);
}

void linux_process_release(linux_process_t *process) {
    unlink_child(process);
    table_unlink(process);
    process_put(process);
}

/* No CPU runs the thread or has its page map loaded any more; the last thread takes the address space with it. */
void linux_thread_release(thread_t *thread) {
    linux_process_t *process = thread->linux_thread->process;
    signal_pending_clear(&thread->linux_thread->pending, process);
    kfree(thread->linux_thread);
    thread_destroy(thread);
    if (!process->process->threads) release_address_space(process);
    linux_wait_queue_wake_all(&process->thread_released);
    process_put(process);
}

void linux_release_vfork_parent(linux_process_t *process) {
    if (process->vfork_done) return;
    process->vfork_done = 1;
    linux_wait_queue_wake_all(&process->vfork_waiters);
}

static void notify_parent(linux_process_t *process) {
    linux_process_t *parent = process->parent;
    if (!parent) { linux_process_release(process); return; }
    struct kernel_sigaction *action = &parent->signal_handlers->actions[SIGCHLD - 1];
    if (process->exit_signal == SIGCHLD &&
        (action->sa_handler == SIG_IGN || (action->sa_flags & SA_NOCLDWAIT))) {
        linux_process_release(process);
        linux_wait_queue_wake_all(&parent->child_events);
        return;
    }
    if (process->exit_signal) {
        int32_t status = process->wait_status;
        signal_information_t information = {
            .code       = (status & 0x7F) ? CLD_KILLED : CLD_EXITED,
            .sender_pid = linux_pid(process),
            .sender_uid = process->uid,
            .status     = (status & 0x7F) ? (status & 0x7F) : ((status >> 8) & 0xFF),
        };
        signal_send_process(parent, process->exit_signal, &information);
    }
    linux_wait_queue_wake_all(&parent->child_events);
}

/* The address space stays until the reaper frees the last thread: a CPU may still run on it until then. */
static void process_finish(linux_process_t *process, int32_t wait_status) {
    if (process->files) { fd_table_release(process->files); process->files = NULL; }
    for (linux_process_t *child = process->first_child; child; ) {
        linux_process_t *following = child->next_sibling;
        child->parent = NULL;
        child->next_sibling = NULL;
        if (child->zombie) linux_process_release(child);
        child = following;
    }
    process->first_child = NULL;
    process->wait_status = wait_status;
    process->zombie      = 1;
    linux_release_vfork_parent(process);
    notify_parent(process);
}

/* Linux mm_release at exit and exec: robust locks get OWNER_DIED, clear_child_tid is zeroed if anyone shares the memory. */
void linux_thread_release_user_memory(linux_thread_t *thread) {
    linux_process_t *process = thread->process;
    uint64_t clear_child_tid = thread->clear_child_tid;
    thread->clear_child_tid = 0;
    if (!process->address_space) return;
    futex_release_robust_list(thread, (int32_t)thread->thread->tid);
    if (!clear_child_tid || (process->live_threads <= 1 && process->address_space->reference_count <= 1)) return;
    if (put_user((int32_t)0, clear_child_tid) == 0) futex_wake_address(clear_child_tid, 1);
}

void linux_thread_exit(int32_t wait_status) {
    linux_thread_t *self = linux_current_thread();
    linux_process_t *process = self->process;
    linux_thread_release_user_memory(self);
    if (--process->live_threads == 0)
        process_finish(process, process->group_exiting ? process->group_exit_status : wait_status);
    thread_exit();
    __builtin_unreachable();
}

void linux_group_exit(int32_t wait_status) {
    linux_thread_t *self = linux_current_thread();
    linux_process_t *process = self->process;
    if (!process->group_exiting) {
        process->group_exiting     = 1;
        process->group_exit_status = wait_status;
    }
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        linux_thread_t *other = thread->linux_thread;
        if (other == self || thread->state == THREAD_DEAD) continue;
        other->killed = 1;
        if (other->sleeping) sched_wake(thread);
    }
    linux_thread_exit(process->group_exit_status);
}

int linux_spawn(const char *path, const char *const *argv, const char *const *envp) {
    linux_process_t *process = linux_process_create(NULL);
    if (!process) return -ENOMEM;
    process->files           = fd_table_create();
    process->signal_handlers = signal_handlers_copy(NULL);
    process->address_space   = address_space_create(process->process->pagemap);
    linux_process_apply_memory_limits(process);
    if (!process->files || !process->signal_handlers || !process->address_space) {
        linux_process_release(process);
        return -ENOMEM;
    }
    trap_frame_t frame;
    memory_set(&frame, 0, sizeof(frame));
    int64_t result = linux_exec(process, path, argv, envp, &frame);
    if (result < 0) {
        serial_puts("[EXEC] cannot start ");
        serial_puts(path);
        serial_puts(": error ");
        serial_put_decimal((uint64_t)-result);
        serial_puts("\n");
        linux_process_release(process);
        return (int)result;
    }
    linux_thread_t *thread = linux_thread_create(process, &frame);
    if (!thread) { linux_process_release(process); return -ENOMEM; }
    sched_add_thread(thread->thread);
    return linux_pid(process);
}
