#pragma once
#include <stdint.h>
#include "lib/memory.h"
#include "compatibility/linux/linux_uapi.h"
#include "wait.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/memory/address_space.h"
#include "compatibility/linux/process/credentials/credentials.h"
#include "compatibility/linux/process/accounting/accounting.h"
#include "compatibility/linux/namespace/namespace.h"
#include "hal/cpu/trap_frame.h"
#include "sched/process.h"
/* Linux processes (thread groups) and threads. See docs/kernel/linux-abi.md. */

typedef int64_t (*syscall_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
#define SYSCALL_MAX 512
/* Syscall handlers take only the arguments they use; the SysV ABI makes the extra registers harmless. */
#define WAIT_STATUS_EXITED(code)  (((code) & 0xFF) << 8)
#define WAIT_STATUS_SIGNALED(signal) ((signal) & 0x7F)
#define WAIT_STATUS_STOPPED_MARK 0x7F      /* low byte of the status of a stopped child; the stop signal is above it */
#define WAIT_STATUS_CONTINUED    0xFFFF    /* status of a child that continued after a stop */
#define SYSCALL(table, number, function) ((table)[number] = (syscall_fn_t)(void *)(function))

typedef struct signal_information {
    int32_t  code;
    int32_t  sender_pid;
    uint32_t sender_uid;
    int32_t  status;
    uint64_t address;
    uint64_t value;          /* si_value of sigqueue */
} signal_information_t;

typedef struct queued_signal {
    int                   signal;
    signal_information_t  information;
    uint32_t              charged_uid;   /* the user whose RLIMIT_SIGPENDING count includes it */
    struct queued_signal *next;
} queued_signal_t;

/* One instance per standard signal, every instance of a real-time signal in FIFO order (docs/kernel/linux-abi.md, "Signals"). */
typedef struct signal_pending {
    uint64_t              mask;
    signal_information_t  information[LINUX_SIGNAL_COUNT];
    queued_signal_t      *queue_head, *queue_tail;
} signal_pending_t;

typedef struct signal_handlers {
    int                     reference_count;   /* atomic: CLONE_SIGHAND sharers drop it outside the process lock */
    struct kernel_sigaction actions[LINUX_SIGNAL_COUNT];
} signal_handlers_t;

typedef struct linux_process {
    process_t              *process;
    struct linux_process   *parent;
    struct linux_process   *first_child;
    struct linux_process   *next_sibling;
    struct linux_process   *next_in_table;
    struct linux_process   *previous_in_table;
    int                     reference_count;   /* 1 until reaped (wait4, or nobody waits), +1 per thread not yet freed */
    int32_t                 process_group;
    int32_t                 session;
    int                     zombie;
    int                     exit_notified;     /* the zombie's parent was notified: wait4 may collect it (its teardown is over) */
    int                     reap_pending;      /* claimed by a wait4, or nobody waits and its exiting thread reaps it: wait4 skips it */
    struct linux_process   *reap_next;         /* on the exiting thread's list of zombies to reap */
    int32_t                 wait_status;       /* encoded like the status word of wait4 */
    int                     exit_signal;       /* sent to the parent on exit, 0 = none */
    int                     group_exiting;
    int32_t                 group_exit_status;
    int                     live_threads;
    int                     vfork_done;
    int                     stopped;           /* group stop in effect: every thread waits on stop_waiters (Linux SIGNAL_STOP_STOPPED) */
    int                     stop_signal;       /* the signal that stopped it */
    int                     stop_unreported;   /* the parent's WUNTRACED wait has not collected the stop yet */
    int                     continue_unreported;   /* the same for WCONTINUED */
    linux_wait_queue_t      stop_waiters;
    namespace_t            *namespaces[NAMESPACE_KIND_COUNT];   /* one reference each; NULL once the process is a zombie */
    struct terminal        *terminal;          /* controlling terminal, referenced; inherited by fork, dropped by setsid */
    int                     exec_in_progress;  /* a thread is in execve and waits for the others to be freed */
    int                     child_subreaper;   /* PR_SET_CHILD_SUBREAPER: orphaned descendants are reparented here */
    int                     unkillable;        /* init: signals with the default action are dropped (Linux SIGNAL_UNKILLABLE) */
    int                     executed;          /* called execve since fork: setpgid from the parent fails (Linux !PF_FORKNOEXEC) */
    uint32_t                exit_uid;          /* real UID of the last thread, for the parent's SIGCHLD and waitid */
    address_space_t        *address_space;   /* replaced under the process lock (execve, exit) */
    fd_table_t             *files;
    spinlock_t              files_lock;        /* keeps files stable for lock-free descriptor lookups (unshare swaps it) */
    struct io_uring_task   *io_uring_task;     /* io_uring requests it submitted; NULL until the first */
    signal_handlers_t      *signal_handlers;
    signal_pending_t        shared_pending;
    struct signalfd        *signalfds;         /* the signalfds this process last read or polled (signalfd.c) */
    linux_wait_queue_t      child_events;      /* wait4 sleepers */
    linux_wait_queue_t      vfork_waiters;
    linux_wait_queue_t      thread_released;   /* the reaper freed one of the threads (execve waits here) */
    uint32_t                umask;
    uint32_t                execution_domain;   /* Linux personality(2) value, kept across fork and exec */
    int                     no_network;         /* PR_OCARINA_SET_NO_NETWORK: inherited, kept across exec, never cleared */
    struct cgroup          *cgroup;            /* referenced for the process's lifetime (cgroup.c) */
    struct cgroup          *cgroup_namespace;  /* root of the cgroup namespace, referenced; NULL = the real root */
    struct linux_process   *cgroup_previous;   /* the cgroup's member list, from creation until the process is a zombie */
    struct linux_process   *cgroup_next;
    uint32_t                cgroup_tasks;      /* threads charged to the cgroup (pids.current) and not yet freed */
    int                     cgroup_member;     /* on that member list */
    struct rlimit           resource_limits[RLIM_NLIMITS];   /* inherited by fork, kept across execve */
    int16_t                 oom_score_adjust;   /* /proc/<pid>/oom_score_adj, inherited by fork */
    uint64_t                start_nanoseconds;  /* monotonic time of creation: field 22 of /proc/<pid>/stat */
    accounting_totals_t     exited_threads;     /* threads already freed (accounting.c) */
    accounting_totals_t     children;           /* children this process reaped, and their own children */
    uint64_t                peak_resident_pages;           /* past address spaces (execve) */
    uint64_t                children_peak_resident_pages;  /* the largest peak among reaped children */
    char                    command_name[16];
    char                    current_directory[VFS_PATH_MAX];
    struct dentry          *working_directory;  /* referenced, like Linux fs->pwd: umount sees its volume busy; NULL = "/" */
    char                    executable_path[VFS_PATH_MAX];
} linux_process_t;

/* Private memory: (address space, virtual address); shared memory: (NULL, physical address). See docs/kernel/linux-abi.md. */
typedef struct futex_key {
    const void *space;
    uint64_t    address;
} futex_key_t;

/* A thread blocked on one futex word, linked into one hash bucket (futex.c): embedded for FUTEX_WAIT, an array for futex_waitv. */
typedef struct futex_waiter {
    futex_key_t          key;
    uint64_t             user_address;        /* futex_waitv: the word to re-read before queueing */
    uint32_t             bitset;
    volatile int         woken;
    thread_t            *thread;
    struct futex_bucket *bucket;              /* NULL once woken or unqueued; changes on requeue */
    struct futex_waiter *previous, *next;
    struct futex_pi_state *pi_state;          /* queued for a priority-inheritance word (never matched by FUTEX_WAKE) */
    futex_key_t          requeue_target;      /* FUTEX_WAIT_REQUEUE_PI: the PI word it may be moved to */
    uint8_t              requeue_priority_inheritance;
    uint8_t              lock_acquired;       /* CMP_REQUEUE_PI took the PI word for it */
    uint8_t              fix_owner_word;      /* handed over at the owner's exit: write our TID into the word */
} futex_waiter_t;

typedef struct linux_thread {
    thread_t             *thread;
    linux_process_t      *process;
    uint32_t              charged_uid;             /* the user whose RLIMIT_NPROC count includes this thread */
    int                   nproc_exceeded;          /* a setuid put the user over the limit: execve fails while it holds (Linux PF_NPROC_EXCEEDED) */
    uint64_t              blocked_signals;
    uint64_t              real_blocked_signals;    /* mask saved by rt_sigtimedwait: never ignored (Linux real_blocked) */
    signal_pending_t      pending;
    uint64_t              saved_blocked_signals;   /* restored after the handler (sigsuspend, ppoll) */
    int                   restore_saved_mask;
    stack_t               alternate_stack;
    uint64_t              clear_child_tid;
    uint64_t              robust_list_head;
    thread_accounting_t   accounting;              /* user and system time, faults (accounting.c) */
    int                   sleeping;                /* in linux_sleep(): signals wake it */
    int                   killed;                  /* exit at the next return to user mode */
    int                   call_nonblocking;        /* MSG_DONTWAIT of the running socket call or the first try of an io_uring operation, never stored in the file */
    int                   no_new_privileges;       /* PR_SET_NO_NEW_PRIVS: inherited, never cleared */
    credentials_t        *credentials;             /* shared until changed, per thread like Linux task->cred */
    linux_wait_entry_t    wait_entry;              /* used while sleeping on a linux_wait_queue_t */
    futex_waiter_t        futex_waiter;            /* used while in FUTEX_WAIT and the PI futex calls */
    struct futex_pi_state *pi_states;              /* contended PI words this thread owns, handed over at exit */
    address_space_t       *space_faulting;         /* a fault that may reclaim holds this space's lock; its reclaim scans it as is */
    int                   pi_states_closed;        /* handed over at exit: no new PI state names it as owner (Linux FUTEX_STATE_DEAD) */
} linux_thread_t;

linux_thread_t  *linux_current_thread(void);
linux_process_t *linux_current_process(void);
trap_frame_t    *linux_current_frame(void);
linux_process_t *linux_process_find(int32_t pid);
/* The same including zombies, which /proc still lists until their parent reaps them. */
linux_process_t *linux_process_find_any(int32_t pid);
/* A reference that keeps the process struct past its reap; take it under the process lock while the pointer is valid. */
void             linux_process_hold(linux_process_t *process);
void             linux_process_put(linux_process_t *process);
/* The process with the smallest PID above pid, zombies included; NULL at the end (readdir of /proc). */
linux_process_t *linux_process_after(int32_t pid);
linux_thread_t  *linux_thread_find(int32_t tid);
linux_process_t *linux_process_table(void);
/* Processes created since boot, failed forks included. */
uint64_t         linux_processes_created(void);
/* The address space of a live process with a reference (address_space_release drops it), else NULL. Process lock. */
address_space_t *linux_process_address_space_hold(linux_process_t *process);
/* Hands the memory limits (RLIMIT_STACK, DATA, AS, MEMLOCK) of process to its address space. */
void             linux_process_apply_memory_limits(linux_process_t *process);
int32_t          linux_pid(const linux_process_t *process);
/* PID 1, the reaper of orphans; NULL before it starts. */
linux_process_t *linux_init_process(void);
/* Credentials of the thread group leader, or of any live thread; NULL for a zombie (Linux __task_cred). Process lock. */
const credentials_t *linux_process_credentials(linux_process_t *process);
/* Installs credentials in thread under the process lock and returns the old pointer, whose reference the caller drops. */
credentials_t   *linux_thread_credentials_swap(linux_thread_t *thread, credentials_t *credentials);
/* Linux kill_ok_by_cred: same real or saved UID as the sender, or CAP_KILL. */
int              linux_may_signal(linux_process_t *target);

/* Process creation and teardown (task.c) */
/* A new process that inherits from parent (the creator); NULL parent makes the first process. */
linux_process_t *linux_process_create(linux_process_t *parent);
/* Makes a set-up process visible under the process lock; share_parent (CLONE_PARENT) links it to its creator's parent. */
void             linux_process_publish(linux_process_t *process, int share_parent);
/* Frees a process nobody can find any more; process_lock_release calls it outside the lock. */
void             linux_process_destroy(linux_process_t *process);
/* Takes a credentials reference and the creator's signal mask; NULL also when the creator's process exits or execs. */
linux_thread_t  *linux_thread_create(linux_process_t *process, const trap_frame_t *frame, credentials_t *credentials,
                                     const linux_thread_t *creator);
/* Installs credentials (a new reference) in the calling thread and drops the old ones (Linux commit_creds). */
void             linux_credentials_commit(credentials_t *credentials);
/* Drops the reaped reference (wait4, a failed fork); the memory goes once the last thread is freed too. */
void             linux_process_release(linux_process_t *process);
/* The reaper's part of thread exit, after the thread's last switch away (docs/kernel/linux-abi.md, "Threads and processes"). */
void             linux_thread_release(thread_t *thread);
void             linux_thread_exit(int32_t wait_status) __attribute__((noreturn));
void             linux_group_exit(int32_t wait_status) __attribute__((noreturn));
void             linux_release_vfork_parent(linux_process_t *process);
/* Starts the init program as PID 1 (docs/kernel/init.md); returns 0 or a negative errno. */
int              linux_start_init(const char *path);

/* execve (exec.c): replaces the image of process and points frame at the new entry. */
int64_t          linux_exec(linux_process_t *process, const char *path, const char *const *argv,
                            const char *const *envp, trap_frame_t *frame);

/* Signals (signal.c) */
int              signal_deliverable(linux_thread_t *thread);
/* Linux signal_wake_up: a sleeping thread wakes, one running on another CPU gets an interrupt, so both reach their
   user-return work (signals, stops, kills) now and not at some later tick. */
void             linux_thread_kick(thread_t *thread);
/* The thread is going to die: killed by exit_group or execve, or SIGKILL is pending (Linux fatal_signal_pending). */
int              signal_fatal_pending(linux_thread_t *thread);
/* 0, or -EAGAIN when a sigqueue-style real-time signal finds the queue full. */
int              signal_send_thread(linux_thread_t *thread, int signal, const signal_information_t *information);
int              signal_send_process(linux_process_t *process, int signal, const signal_information_t *information);
/* Frees the queued real-time instances (thread or process teardown, under the process lock or once nobody can reach it). */
void             signal_pending_clear(signal_pending_t *pending);
/* Sets the blocked mask of the calling thread; process-wide signals it now blocks go to a thread that takes them. */
void             signal_mask_set(linux_thread_t *thread, uint64_t mask);
/* Takes the next pending signal in allowed: the thread's own first, then the process's; 0 when none. */
int              signal_dequeue(linux_thread_t *thread, uint64_t allowed, signal_information_t *information);
/* Shutdown fallback: sends signal to every live process, as from the kernel (SI_KERNEL). */
void             signal_send_all_processes(int signal);
/* Kernel-originated signal to every member of a process group (the terminal driver's SIGINT, SIGHUP, SIGWINCH). */
void             signal_send_group(int32_t group, int signal);
/* POSIX orphaned process group: no member has a parent in another group of the same session. */
int              signal_group_orphaned(int32_t group, int32_t session);
/* Some live process of the session is in the group (the terminal foreground group and setpgid must stay inside the session); process lock. */
int              linux_process_group_in_session(int32_t group, int32_t session);
/* CLOSE_RANGE_UNSHARE and unshare(CLONE_FILES): a descriptor table shared with another process becomes a private copy. */
int              linux_files_unshare(void);
/* fork and clone: the caller has reached RLIMIT_NPROC of its real user, or an execve after setuid must wait (-EAGAIN), else 0. */
int              linux_process_limit_check(const credentials_t *credentials, const linux_process_t *process);
int              linux_exec_limit_check(void);
/* The thread blocks or ignores signal: a background read or write is then not stopped (POSIX tty_check_change). */
int              signal_blocked_or_ignored(const linux_thread_t *thread, int signal);
/* A process became a zombie: its stop ends, and its group and its children's groups may have become orphaned
   (first_orphan heads the list of orphan_count children just reparented). */
void             signal_process_exited(linux_process_t *process, linux_process_t *first_orphan, int orphan_count);
void             signal_force(linux_thread_t *thread, int signal, const signal_information_t *information);
void             signal_reset_on_exec(linux_process_t *process);
signal_handlers_t *signal_handlers_copy(const signal_handlers_t *source);
void             signal_handlers_release(signal_handlers_t *handlers);
/* poll_syscalls.c: the sigmask of ppoll, pselect6, epoll_pwait and io_uring_enter for one wait (0 or -EINVAL/-EFAULT). */
int              signal_mask_apply_temporary(uint64_t mask_address, uint64_t mask_size);
/* Restores the caller's mask unless result is -EINTR (then the handler runs with the temporary one). */
void             signal_mask_finish_temporary(int64_t result);
void             linux_return_to_user(trap_frame_t *frame);
/* The same after a syscall: -ERESTARTSYS restarts it or becomes EINTR, -ERESTARTNOINTR always restarts (frame->vector holds the syscall number). */
void             linux_return_from_syscall(trap_frame_t *frame);
/* Read without the kernel lock: work the return path must do before this thread may go back to user mode. */
int              linux_return_work_pending(linux_thread_t *thread, const trap_frame_t *frame);
void             linux_signal_initialize(void);   /* installs the exception hook */

/* Futex helpers used by thread exit and exec (futex.c) */
int              futex_wake_address(uint64_t user_address, int count);
void             futex_release_robust_list(linux_thread_t *thread, int32_t tid);
/* Hands every contended PI word the thread owns to its first waiter (Linux exit_pi_state_list); at exit for good. */
void             futex_release_pi_states(linux_thread_t *thread, int thread_exits);
void             linux_thread_release_user_memory(linux_thread_t *thread, int thread_exits);

/* RLIMIT_* defaults of the first process; later ones inherit their parent's (system_syscalls.c). */
void             linux_resource_limits_default(struct rlimit *limits);

/* Time (time.c) */
uint64_t         linux_monotonic_nanoseconds(void);
int64_t          linux_realtime_seconds(void);
/* After a resume from S3 (system/time/time.c): the vDSO clock page and CLOCK_REALTIME follow the re-based clock. */
void             linux_time_resume(void);
/* tv_sec >= 0 and 0 <= tv_nsec < 10^9 (Linux timespec64_valid). */
int              linux_timespec_valid(const struct timespec *time);
uint64_t         linux_timespec_to_ticks(const struct timespec *duration);
uint64_t         linux_deadline_from_timespec(const struct timespec *time, int clock, int absolute);
/* The same deadline in monotonic nanoseconds, for linux_sleep_until (never 0, so it always means a deadline). */
uint64_t         linux_deadline_nanoseconds(const struct timespec *time, int clock, int absolute);

/* Syscall registration, one function per topic file */
void linux_register_file_syscalls(syscall_fn_t *table);
void linux_register_process_syscalls(syscall_fn_t *table);
void linux_register_signal_syscalls(syscall_fn_t *table);
void linux_register_memory_syscalls(syscall_fn_t *table);
void linux_register_futex_syscalls(syscall_fn_t *table);
void linux_register_time_syscalls(syscall_fn_t *table);
void linux_register_poll_syscalls(syscall_fn_t *table);
void linux_register_socket_syscalls(syscall_fn_t *table);
void linux_register_event_syscalls(syscall_fn_t *table);
/* fcntl F_ADD_SEALS and F_GET_SEALS on a memfd (event_syscalls.c). */
int64_t memfd_add_seals(open_file_t *file, uint32_t seals);
int64_t memfd_get_seals(open_file_t *file);
void linux_register_filesystem_syscalls(syscall_fn_t *table);
void linux_register_system_syscalls(syscall_fn_t *table);
void linux_register_reboot_syscalls(syscall_fn_t *table);
void linux_register_scheduler_syscalls(syscall_fn_t *table);
void linux_register_log_syscalls(syscall_fn_t *table);
void linux_register_io_uring_syscalls(syscall_fn_t *table);
void linux_register_credential_syscalls(syscall_fn_t *table);
void linux_register_inotify_syscalls(syscall_fn_t *table);
void linux_register_namespace_syscalls(syscall_fn_t *table);
void uts_namespace_register_syscalls(syscall_fn_t *table);

/* prctl takes five arguments; the credential options live in credential_syscalls.c (-EINVAL for unknown options). */
typedef struct prctl_arguments { uint64_t option, argument2, argument3, argument4, argument5; } prctl_arguments_t;
int64_t linux_credentials_prctl(const prctl_arguments_t *arguments);

/* User memory goes through copy_from_user/copy_to_user (kernel/mm/virtual/user_memory.h, see docs/kernel/kernel-hardening.md). */
uint64_t string_length(const char *text);
void string_copy(char *destination, const char *source, uint64_t capacity);
int  string_equal(const char *left, const char *right);
/* Copies a user path into a VFS_PATH_MAX buffer: 0, -EFAULT, -ENAMETOOLONG or -ENOENT (empty path). */
int  linux_copy_path_from_user(char *destination, uint64_t user_path);
/* Absolute path for dirfd + user path (AT_FDCWD = current directory); 0 or a negative errno. */
int  linux_resolve_path(int dirfd, uint64_t user_path, char *out);
