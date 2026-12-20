# Scheduler, SMP, timers and locking

This page covers how threads are scheduled on all CPUs, how the kernel serializes its own code, how time is kept
without a periodic tick, and the lock order. Code: `kernel/sched/` (scheduler, kernel lock, timer queues, balanced
tree), `kernel/hal/cpu/` (per-CPU setup, SMP bring-up, LAPIC, TLB shootdown), `kernel/hal/platform/` (clock, PIT, HPET, CMOS RTC).

## Per-CPU state
Every CPU has a `per_cpu_t` (`kernel/hal/cpu/smp/per_cpu.h`) in `per_cpu_blocks[]`, reached through `MSR_GS_BASE` (kernel) and
`swapgs` on every ring-3 entry and exit. It holds the syscall stack slots, the current thread, the reschedule flag, the
idle flag and the active page map. `cpu_initialize_current(index)` (`kernel/hal/cpu/cpu.c`) does the same setup on the
bootstrap CPU and on every application processor (AP): EFER.SCE/NXE, CR4.OSFXSR, its own GDT + TSS, the IDT, GS base,
the syscall MSRs. It also has two empty hooks, one for a microcode update (backlog INST-2) and one for the
machine-check banks (REL-3). `gdt_set_tss_rsp0(cpu, stack)` updates only that CPU's TSS. Each TSS also gets three
interrupt stacks (IST 1-3, guarded kernel stacks) for #DF, NMI and #MC, see [kernel-hardening.md](kernel-hardening.md#kernel-stacks-sec-7). The LAPIC LVTs of each CPU
are set by `local_apic_initialize_application_processor()` and the LAPIC timer by
`system_timer_initialize_application_processor()`.

APs are started by Limine (`kernel/hal/cpu/smp/smp.c`). Each AP runs the per-CPU setup, sets its bit in `per_cpu_online_mask`,
sends the bootstrap CPU a reschedule IPI and enters `sched_idle()`. The bootstrap CPU waits in `hlt` (woken by those
IPIs or a 1 s one-shot timer) and prints `[SMP] N CPUs online, threads run on all of them`.

## Kernel lock
User code runs on all CPUs at once. Kernel code still runs under one **kernel lock** (`kernel/sched/kernel_lock.c`), the
first step that the Linux, Windows and macOS personalities need, because their tables (fd tables, pipes, sockets, VFS,
address spaces, `kernel/compatibility/linux/process/wait.c`) have no locks of their own (the PMM, the heap's slab caches and the page cache
have spinlocks).
- Taken by `syscall_handle` for every Linux system call that is not lock-free (below; NT and Mach calls never take it),
  by
  io_uring task work on the way to user mode, and when a kernel thread starts (`sched_thread_start`; user threads,
  NT and Mach threads and those started by `kernel_thread_start_lock_free` set `starts_without_kernel_lock`).
- Dropped at every return to ring 3 (`trap_return` → `scheduler_return_to_user`, `linux_enter_userspace`).
- It is a sleeping lock with FIFO hand-off: a waiter blocks, and the releaser makes the first waiter the owner before
  it wakes it. `schedule()` drops it across a context switch and takes it back afterwards with the same depth.
- Interrupt handlers never take it. Anything an interrupt handler touches needs a spinlock (see the lock order).

Cost: the calls that take it are serialized, and a contended call sleeps until the lock is handed over. Pure user-mode
work scales: the step-10 test measures about 3.6 CPUs of work from 4 threads.

### Kicking a thread
A thread running in user mode notices a signal, stop, kill or freeze only when it enters the kernel. The sender calls
`linux_thread_kick` (Linux `signal_wake_up`): a sleeping thread is woken, and a thread running on another CPU gets a
reschedule IPI, whose return path delivers the work. Without it a CPU with no timer tick (tickless) could run a
stopped process's thread on.

A thread sleeps without the kernel lock in `futex`, `nanosleep` and `clock_nanosleep`, so a sender and a sleeper can
meet on two CPUs. `linux_sleep_until` stores `sleeping = 1` before it checks for signals, and `linux_thread_kick` puts
a full fence between the sender's store (the pending signal, the stop) and its read of `sleeping`: either the sleeper
sees the signal, or the sender sees `sleeping` and wakes it. A wake that comes before the sleeper blocks leaves the
wake-up permit (`wakeup_pending`), so the block returns at once.

### Lock-free system calls
The calls in `lock_free_syscalls[]` (`kernel/compatibility/linux/syscall.c`) run on every CPU at once, each with the
locking listed here. Step 10 checks it: 4 threads must make at least 2.5 times the `gettid` calls of one thread
(`OCARINA-SCHED-SYSCALL-SCALING`; under the kernel lock they make about the same number), and the same for futex
wakes on a private word (`OCARINA-SCHED-FUTEX-SCALING`), eventfd and pipe write-read pairs and `epoll_wait` calls on
each thread's own files (`EVENTFD-`, `PIPE-` and `EPOLL-SCALING`); `OCARINA-SCHED-FILE-RACES` checks that pipe writes
stay whole, reads race `close` and `dup2` safely and blocked `epoll_wait` callers wake; `OCARINA-SCHED-FILE-CALL-RACES`
runs 4 threads through `mkdir`, `rename`, `ftruncate`, `fchmod`, `truncate` and `rmdir` on one tree while `getdents64`
lists it and `fchdir` flips the cwd, two readers of one directory descriptor that must get each entry once, `flock`
holders that must never overlap, inotify watches added and removed while files change, `epoll_ctl` adds and deletes
(and a nested epoll file whose reverse add must give `ELOOP`) racing `epoll_wait` and `close`, and two threads re-arming
one timerfd. It counts `gettid`, not `clock_gettime`, because an HPET
read is an emulated device access that takes QEMU's own global lock.

| Calls | Their own locking |
|-------|-------------------|
| `clock_gettime`, `clock_getres`, `gettimeofday`, `time` | `clock_lock` (a leaf spinlock in `system/time.c`) guards the NTP state and the time zone; `adjtimex`, `clock_settime` and `settimeofday` change them under it. `CLOCK_PROCESS_CPUTIME_ID` walks the thread list under the process lock |
| `getpid`, `gettid`, `getcpu` | read the caller's own process and thread |
| `sched_yield` | the run queue locks |
| `nanosleep`, `clock_nanosleep` | none: the sleep publishes `sleeping` first ("Kicking a thread") |
| `futex`, `futex_waitv`, `set_robust_list` | a spinlock per hash bucket; a shared word's key reads the region tree under the address-space lock (shared). The priority-inheritance commands take the PI lock (linux-abi.md, "Futexes") |
| `read`, `write`, `readv`, `writev`, `pread64`, `pwrite64` | the descriptor lookup ("Files without the kernel lock"); then the file's own lock, or the kernel lock for a file whose operations are not `lock_free` |
| `poll`, `ppoll`, `epoll_wait`, `epoll_pwait`, `epoll_pwait2` | the same per descriptor; the epoll instance's mutex and ready-list lock (linux-abi.md, "epoll"). A temporary signal mask is set with `signal_mask_set` ("Process lock") |
| `close`, `dup`, `dup2`, `dup3` | the descriptor table's spinlock, which growing the table holds too; a closed file's teardown takes the kernel lock unless its operations set `release_lock_free` ("Files without the kernel lock") |
| `fcntl`, `ioctl` | the descriptor and its table held by references (`descriptor_reference_t`): `F_DUPFD`, `F_GETFD`, `F_SETFD`, `FIOCLEX` and `FIONCLEX` change the table under its spinlock, `F_SETFL` and `FIONBIO` the status flags atomically, record locks take the file-lock table lock and seals the VFS lock. A file whose operations are not `lock_free` runs its ioctl under the kernel lock, like its read and write; `BLKRRPART` takes it for the partition rescan (backlog BLK-1) |
| `socket`, `socketpair`, `bind`, `listen`, `connect`, `accept`, `accept4`, `shutdown`, `getsockname`, `getpeername`, `setsockopt`, `getsockopt` | the descriptor lookup that takes the kernel lock for a file that is not `lock_free` (netlink); AF_INET, AF_INET6 and AF_PACKET take the network lock, `AF_BLUETOOTH` and `AF_ALG` the shim lock. An AF_UNIX socket has a **state lock** for bind, listen, connect and its accept queue (Linux `unix_state_lock`) and a reference count (Linux `sock_hold`): a lookup by name takes a reference under the socket list lock, so a listener closing on another CPU is marked `SOCK_ST_CLOSED` under its state lock and freed by the last reference. A new netlink socket registers its observers under the kernel lock |
| `personality` | an atomic exchange of the execution domain, which `fork` and `execve` read atomically |
| `unshare` | `CLONE_FILES` like `close_range`'s unshare; namespaces and the cgroup namespace under the process and cgroup locks, like `setns` |
| `close_range` | the table held by a reference, each next descriptor found under its spinlock; `CLOSE_RANGE_UNSHARE` (and `unshare(CLONE_FILES)`) copies the table it holds by a reference and swaps `process->files` under `files_lock` only if no other thread swapped it first |
| `sendto`, `recvfrom`, `sendmsg`, `recvmsg`, `sendmmsg`, `recvmmsg` | the same lookup; an AF_UNIX connection's mutex, or the network stack's lock for AF_INET, AF_INET6 and AF_PACKET (network-stack.md, "Locking"). Netlink sockets take the kernel lock |
| `open`, `openat`, `creat`, `stat`, `lstat`, `fstat`, `newfstatat`, `statx`, `access`, `faccessat`, `faccessat2`, `readlink`, `readlinkat`, `getcwd`, `lseek` | the VFS lock for the path walk, the cwd and ramfs nodes (filesystems.md, "Locking"); the operations of other filesystems and drivers (`open`, `stat` of an ext4 or sysfs node) take the kernel lock for themselves, and `/proc/<pid>` locks itself (filesystems.md, "Locking"). Permission checks read the calling thread's own credentials, which only that thread replaces |
| `chdir`, `fchdir`, `mkdir`, `mkdirat`, `rmdir`, `unlink`, `unlinkat`, `rename`, `renameat`, `renameat2`, `symlink`, `symlinkat`, `truncate`, `chmod`, `fchmodat`, `chown`, `lchown`, `fchownat`, `utimensat`, `statfs`, `sync` | the VFS lock for the path walk, the cwd and ramfs, like `open`; other filesystems' operations take the kernel lock for themselves. `chmod` and `chown` hold the vnode's operation lock across the check and the change (Linux `inode_lock`); `sync` writes each dirty page under its vnode's operation lock |
| `fchmod`, `fchown`, `ftruncate`, `fsync`, `fdatasync`, `syncfs`, `sync_file_range`, `fallocate`, `fadvise64`, `readahead`, `fstatfs` | a referenced descriptor lookup that never takes the kernel lock (`fd_get_current_reference`): the calls only use the vnode, whose operations lock themselves (`vfs_operation_begin`) |
| `getdents64` | the same lookup; the open file's position lock holds the directory cursor across the user copies (Linux `f_pos_lock`), so two threads on one descriptor never get the same entry |
| `preadv`, `pwritev`, `sendfile`, `copy_file_range` | like `read` and `write`; bytes given back to the shared position move it under the VFS lock |
| `flock` | the file-lock table lock (linux-abi.md, "File locks"); a sleeper drops it while it waits |
| `inotify_init`, `inotify_init1`, `inotify_add_watch`, `inotify_rm_watch` | the VFS lock for the watches and the event queue; the instance count is atomic and the instance file is `lock_free` |
| `timerfd_create`, `timerfd_settime`, `timerfd_gettime`, `memfd_create` | `fd_install_current`; the calls hold the timerfd by a reference, its spinlock guards the expiration fields and a settime lock orders the cancel and the re-arm of two `timerfd_settime` calls |
| `select`, `pselect6` | like `poll`; the table size is read from a referenced table |
| `epoll_ctl` | the target held by a reference, the instance's mutex, a spinlock for each file's list of interests, and the nesting lock for adding an epoll file (linux-abi.md, "epoll") |
| `mmap`, `munmap`, `mprotect`, `brk`, `mremap`, `madvise`, `mlock`, `mlock2`, `munlock`, `mlockall`, `munlockall`, `msync` | the address-space lock, exclusive (memory.md, "Address-space lock"); swap slots go through the swap lock; a driver's mmap operation takes the kernel lock in the descriptor lookup. `mlock` faults pages in like a page fault, `msync` writes back under the file's own lock (memory.md, "Reclaim") |
| `getuid`, `geteuid`, `getgid`, `getegid`, `getresuid`, `getresgid`, `getgroups`, `arch_prctl`, `set_tid_address`, `getpgrp`, `umask`, `getrandom` | none: the calling thread's own credentials, FS and GS base and clear-tid address; `umask` is an atomic exchange; the random generator has its pool lock |
| `pipe`, `pipe2`, `eventfd`, `eventfd2`, `epoll_create`, `epoll_create1` | the new file is installed with `fd_install_current`, which holds the descriptor table by a reference (`OCARINA-SCHED-CREATE-SCALING`) |
| `rt_sigprocmask`, `rt_sigpending`, `sigaltstack`, `rt_sigreturn`, `rt_sigsuspend`, `pause` | none: only the thread writes its own mask and alternate stack; senders read the mask atomically. A process-wide signal the thread starts to block while it is pending is handed to another thread under the process lock (Linux `retarget_shared_pending`) |
| `uname`, `sethostname`, `setdomainname`, `setns` | the process lock for the namespace pointers and the UTS names; `setns` holds its nsfs file by a reference (process-management.md, "Namespaces") |
| `kill`, `tkill`, `tgkill`, `rt_sigqueueinfo`, `rt_tgsigqueueinfo`, `rt_sigaction`, `rt_sigtimedwait`, `signalfd`, `signalfd4` | the process lock ("Process lock"): the target lookup and the send share one hold of it; user copies run before or after it. signalfd files are `lock_free` |
| `getpriority`, `setpriority`, `sched_setaffinity`, `sched_getaffinity`, `get_robust_list`, `sysinfo` | the process lock for the target thread lookup, its credentials and the process table; the nice value and CPU mask change under the run queue locks |
| `adjtimex`, `clock_adjtime`, `clock_settime`, `settimeofday` | `clock_lock` |
| `syslog` | the syslog lock (a sleeping lock for the syslog readers and line buffers, ranked before the address-space lock); a blocking read waits outside it |
| `reboot`, `kexec_load` | the shutdown claims itself atomically and each step locks for itself (network lock, VFS lock, the block request queues, hot-plug lock); `kexec_load` and `reboot(LINUX_REBOOT_CMD_KEXEC)` share Linux's `kexec_trylock` (`kexec_busy`), so the image cannot change once a kexec reboot has started |
| `shm_create` | an atomic shared-memory budget; the node goes through the VFS lock and the descriptor through `fd_install_current` |
| `clone`, `clone3`, `fork`, `vfork` | the process lock attaches the new thread and counts live threads; the cgroup lock ("Cgroup lock") charges and places it. A new process (no `CLONE_THREAD`) is copied without the kernel lock: the address-space copy holds the parent's space exclusively and may reclaim (stage 8), the cwd is copied under the VFS lock that `chdir` changes it under, and a failed child's teardown drops atomic references. `CLONE_CHILD_SETTID` writes into the child's space under that space's lock. Inherited groups, limits and the terminal are read under the process lock, and `CLONE_PARENT`'s parent link in the hold that publishes the child |
| `exit`, `exit_group` | the process lock counts live threads, kills the others, reparents, marks the zombie and notifies the parent; the terminal lock hangs up a session leader's terminal ("Terminal locks"); the cgroup lock moves the zombie. File teardown takes the kernel lock in `fd_table_release`, io_uring cancellation in `io_uring_task_cancel` (only for a process that submitted), and the PI lock hands on the priority-inheritance futexes an exiting thread holds |
| `execve`, `execveat` | the exec claims `exec_in_progress` under the process lock before it kills the other threads, so a second exec gets `-EAGAIN` (Linux `de_thread`); the new space is built privately (stage 8) and swapped under the process lock, which also covers the executable path, the command name and `executed`; the cwd is joined under the VFS lock, signal actions reset under the process lock and close-on-exec descriptors are found under the table's spinlock |
| `mount`, `umount2`, `swapon`, `swapoff` | a block device has one claim at a time (`block_device_claim`, Linux `bd_prepare_to_claim`): a mount or swap area takes it before it probes and gives it back when it fails or goes, so the device never holds a filesystem and swap at once. The probe reads the disk through the request queues, which lock themselves; the mount table and the unmount's busy check take the VFS lock, and the unmount operation itself runs under its filesystem's lock (`vfs_operation_begin`). Swap areas change under the swap lock, `swapoff` swaps pages back like reclaim (stage 8) and the encryption key is made once under its own lock |
| `wait4`, `waitid` | the process lock for the search, the report and its consumption (a collected zombie is claimed with `reap_pending` and is collectable only once `exit_notified` is set); the reap runs after it (process-management.md) |
| `getppid`, `getpgid`, `getsid`, `setpgid`, `setsid`, `prctl`, `getrusage`, `times` | the process lock for the parent link, groups and sessions (`setsid` drops the controlling terminal in the same hold), the subreaper flag, the command name, the thread list and the reaped-children totals; every `prctl` option changes only the caller's own state |
| `setuid`, `setgid`, `setreuid`, `setregid`, `setresuid`, `setresgid`, `setfsuid`, `setfsgid`, `setgroups`, `capget`, `capset` | the calling thread's own credentials, swapped under the process lock; `capget` of another thread reads them under it; the memory limits are computed under the process lock and stored under the space's exclusive lock |
| `getrlimit`, `setrlimit`, `prlimit64` | the process lock for the lookup, the permission check and the limits; the target is held by a reference; another process's address space is held by a reference while its limits change, since that process's `execve` may replace it |

Rules for a lock-free call:
- **Return path:** `linux_return_work_pending` reads, without the lock, whether a signal, a stop, a freeze, io_uring
  work, a CPU-time limit or a bad register state waits; only then it runs the normal return path, which takes no
  kernel lock either: delivery, group stops and exits use the process lock, the freezer the cgroup lock, and only
  io_uring task work still takes the kernel lock. A signal sent just after that check is delivered at the next kernel
  entry, as for a thread in user mode. User-mode exceptions, page faults and interrupt returns run the same path without
  the kernel lock.
- **Faults on user memory:** a fault in `copy_to_user` runs like a user page fault, without the kernel lock
  (`kernel_fault_on_user_memory`). With interrupts off it only resolves what needs no sleep and otherwise fails with
  `-EFAULT`, like Linux's `pagefault_disable`.
- **Slow cases:** a call may take the kernel lock for a rare case; the return path drops it.
- **Restarts:** a lock-free call that returns `-EINTR`, `-ERESTARTSYS` or `-ERESTARTNOINTR` always takes the normal
  return path, which restarts it or delivers the signal.

### Files without the kernel lock
- **Wait queues** (`linux_wait_queue_t`) have a spinlock taken with interrupts off; wake functions run under it, so
  they never sleep. An entry marked `needs_kernel_lock` (io_uring's poll hooks) is left to the services thread when the
  waker does not hold the kernel lock; the services thread wakes the other entries without it and those entries in a
  second pass under it. `linux_wait_queue_destroy` waits until a wake the services thread runs on that queue is over,
  so a file released on another CPU never frees a queue under it. A sleeper whose waker may run without the
  kernel lock queues itself before it checks its condition (`linux_wait_queue_sleep_unless`, or a poll set).
- **Descriptor lookups**: `fd_get_current_reference` reads `process->files` under `files_lock` (so `close_range`'s unshare
  cannot free the table under it) and the slot under the table's spinlock, and takes a reference; `fd_get_call_reference`
  also takes the kernel lock for a file that is not `lock_free`. There is no lookup without a reference: code under the
  kernel lock holds one too, because a close on another CPU may free a file without the kernel lock.
- **Descriptor tables**: every slot and bitmap change, the growth that swaps the block and every bitmap walk
  (`fd_next_open`, `fd_close_on_exec_get`, execve's close-on-exec pass) run under the table's spinlock. Users of another
  process's table (`/proc/<pid>/fd`) hold it by a reference (`fd_table_reference_of`), so its last reference is dropped
  without any lock.
  `close` and `dup` reference the table itself (`fd_table_current_reference`); `close` takes the file-lock table lock
  for POSIX record locks only in a table that ever held one (`posix_locks_used`, set before the first lock like Linux's
  per-inode `i_flctx` test; a fence pairs with `F_SETLK`'s check that the descriptor is still open), so a compositor's
  `flock` on its socket lock file does not slow every other process's `close`.
- **Open files and tables**: the reference counts are atomic. A file whose operations set `release_lock_free` is torn
  down by whoever drops its last reference, without the kernel lock: eventfd, timerfd, epoll, inotify, pipes, signalfd
  and files on a `lock_free` filesystem or driver (ramfs, memfd, `/dev/shm`, evdev; the driver's `close` runs under its
  operation lock). Every other file drops its last reference under the kernel lock (Linux `refcount_dec_and_lock`) and
  is torn down there. The teardown's record locks (the file-lock table lock) and epoll interests (each instance's mutex
  and the interest-list spinlock) have their own locks; the table lock is taken only for a description that ever
  held a flock or OFD lock (`locks_owned`), so a lock file held elsewhere does not serialize every last close.
- **File types** set `lock_free` in their `file_operations_t` once read, write and poll use their own locks: pipes (a
  sleeping mutex for the ring), eventfd and timerfd (spinlocks), epoll, inotify (the VFS lock), AF_UNIX sockets (a mutex per connection),
  pseudoterminal masters and slaves ("Terminal locks"), block device files (the request queues and drivers), `AF_BLUETOOTH` and `AF_ALG` sockets and `/dev/vhci` (the Linux driver shim's lock, [bluetooth.md](../drivers/bluetooth.md#locking-klock-1)). Every other file takes the kernel lock in the lookup, until its
  stage converts it.

### Terminal locks
Each `terminal_t` (`kernel/compatibility/linux/terminal/`) has a sleeping lock for its rings, termios, window size,
open counts, session and foreground group, like Linux's per-tty locks; its reference count is atomic.
- Reads and writes hold it and drop it only to sleep. They see only the bounce buffer, so nothing under it touches user
  memory; ioctls copy their argument in before the lock and out after it (`request_run`).
- Poll runs without it: the ring indexes and open flags are read atomically, and the wait-queue locks order them
  against the writers' wake-ups.
- Job control takes the process lock inside the terminal lock: SIGTTIN and SIGTTOU checks (`terminal_check_change`),
  controlling-terminal changes (`terminal_acquire`, `terminal_give_up`, `TIOCSPGRP`), and the hangup's signals and
  process-table scan. A process's `terminal` pointer changes only under the process lock, so `setsid`, fork,
  `/proc/<pid>/stat` and `/dev/tty` read and reference it there.
- The `/dev/ptmx`, `/dev/pts/N` and `/dev/tty` nodes are `lock_free` vnodes: opens run under the VFS lock, which also
  guards the terminal index table; the master's release takes the VFS lock only after it dropped the terminal lock.
- The `ioctl` call itself still takes the kernel lock until stage 7 converts the device ioctls; it ranks first anyway.

`OCARINA-SCHED-TERMINAL-RACES` writes into one master from 2 threads while a reader takes every byte from the slave,
and starts sessions that take the terminal, stop a background writer with SIGTTOU and hang up while the window size
flips.

### Process lock
`kernel/compatibility/linux/process/process_lock.c` is one recursive sleeping mutex for the Linux personality, where
Linux has `tasklist_lock` and a `siglock` per process. It guards:
- the process table, the parent and child tree, process groups and sessions, `zombie`, `live_threads` and the process
  reference count;
- each process's thread list (`thread_attach`, `thread_destroy`) and the life of what the PID and TID lookups return: a
  thread or process leaves the lookup under the lock, so a sender that found it under the lock may use it until it
  unlocks;
- signal state: pending sets and queues, handler tables, group stop and job-control flags, signalfd lists;
- each thread's credentials pointer: `linux_thread_credentials_swap` replaces it under the lock, and the caller drops
  the old reference afterwards;
- each process's namespace pointers and the UTS host and domain names;
- each process's controlling-terminal pointer, resource limits, command name, subreaper flag and `exit_notified`, and
  its `address_space` pointer as other processes see it: `execve` swaps it and the last freed thread detaches it
  under the lock (with the peak-RSS accounting), and the space is freed after unlocking.

Rules:
- Nothing under it copies user memory or takes the address-space, network, VFS or volume locks. `kmalloc` never
  reclaims, so it may allocate.
- Teardown that needs those locks runs after the outermost unlock. A process whose last reference goes under the lock
  is queued and freed by `process_lock_release` (`linux_process_destroy`). A zombie nobody waits for (SIGCHLD ignored,
  `SA_NOCLDWAIT`, no parent) is marked `reap_pending`, which wait4 skips, and its exiting thread reaps it after
  unlocking (`reap_queued`).
- `linux_process_publish` puts a process in the lookup, the table and the tree only once its handlers, files and
  address space are set up. `thread_allocate` and `thread_attach` split `thread_create`, so a thread joins the list
  only once its Linux state is set.
- Only the thread itself writes its blocked mask, with `signal_mask_set`: an atomic store, then the process-wide
  signals it newly blocks are retargeted under the lock.
- A sleeper whose waker may run without the kernel lock checks its condition once queued:
  `linux_wait_queue_sleep_killable` takes a `ready` predicate (group stop, vfork, execve, cgroup freeze), and wait4
  uses `linux_wait_queue_sleep_unless`.
- The per-user counts behind RLIMIT_NPROC and RLIMIT_SIGPENDING (`user_counts.c`) have their own spinlock.

One lock serialises every signal sender. Splitting it into a per-process signal lock and a table lock, as Linux does,
is ticket PROCESS-LOCK.

### Cgroup lock
`cgroup_lock_acquire` (`kernel/compatibility/linux/cgroup/cgroup.c`) is one recursive sleeping mutex, like Linux's
`cgroup_mutex` and `css_set_lock` in one. It guards the cgroup tree, each cgroup's member list, task, populated, parked
and frozen counts, the cgroup reference counts, `process->cgroup` and the cgroup namespace pointer, and the freezer.
- It ranks after the VFS and volume locks and before the process lock: cgroupfs path operations arrive with the VFS lock
  held, and under the cgroup lock only the process lock (thread lists, credentials) and spinlocks are taken.
- An inotify event on a cgroup file (`cgroup.events`, `memory.events`) is queued with a reference to its vnode and sent
  by the outermost `cgroup_lock_release`, because inotify takes the VFS lock. Pollers are woken at once.
- A migration (`cgroup.procs`, `CLONE_INTO_CGROUP`) takes the process's address-space lock first, then the cgroup lock:
  page faults charge `process->cgroup` under the address-space lock alone. The process is held by a reference
  (`linux_process_hold`), not by the kernel lock.
- cgroupfs writes run under the VFS lock and the cgroup lock, except files marked `CGROUP_FILE_LOCKS_ITSELF`:
  `cgroup.procs` (the migration above) and the `memory.*` limits, whose reclaim takes address-space locks; those keep
  the kernel lock of the cgroupfs operation.
- A new thread copies its creator's signal mask before it is attached, and the attach is refused under the process lock
  when `exit_group` or `execve` is killing the creator's threads (Linux `copy_process`).
`OCARINA-SCHED-CGROUP-RACES` starts and joins threads from 2 threads while a third moves the process between two
cgroups; the pids counts must settle at 0 and both cgroups must be removable.

### Removing the kernel lock (KLOCK-1)
Each stage moves a group of calls to their own locks, keeps `make test` green and extends the scaling check:
1. ✅ Dispatch per call, lock-free time and identity calls, `clock_lock`, the step-10 scaling check.
2. ✅ A vDSO: `clock_gettime`, `gettimeofday`, `time` and `getcpu` without entering the kernel ([linux-abi.md](linux-abi.md#vdso)); step 10 checks it (`OCARINA-SCHED-VDSO`).
3. ✅ Sleeping without the lock (`nanosleep`, `clock_nanosleep`) and futex with hashed bucket spinlocks; a woken
   waiter's bucket pointer clears last, so it cannot exit while `sched_wake` still uses it (Linux `wake_q`).
4. ✅ Memory: a sleeping reader-writer lock per address space (docs/kernel/memory.md, "Address-space lock"). Anonymous,
   copy-on-write and device-memory page faults run without the kernel lock on every CPU at once; step 10 checks that 4
   threads fault at least twice the pages per second of one (`OCARINA-SCHED-FAULT-SCALING`).
   4b. ✅ `mmap`, `munmap`, `mprotect`, `brk`, `mremap` and `madvise` hold only the exclusive space lock. Swap has its
   own lock, and writable shared mappings are counted atomically against `F_SEAL_WRITE` (memory.md, "Swap" and
   "Address-space lock"). `OCARINA-SCHED-MEMORY-RACES` runs 4 threads through those calls with their data checked
   while `/proc/self/maps` is read, and races `F_SEAL_WRITE` against shared mappings.
5. ✅ Files: a lock per fd table; pipes, eventfd, epoll, timerfd and sockets get a lock each: wait-queue locks, the
   descriptor lookup, pipes, eventfd, timerfd, epoll, AF_UNIX sockets ("Files without the kernel lock"), `close` and
   `dup`; step 10 checks that 4 threads make at least 2.5 times the round trips of one for each (1.5 for `dup` and
   `close`, which share one table lock as on Linux). The network stack has its own lock (network-stack.md, "Locking"),
   so AF_INET, AF_INET6 and AF_PACKET sockets are `lock_free`; `OCARINA-SCHED-INET-RACES` checks loopback TCP and UDP
   from 4 threads. Netlink sockets stay on the kernel lock until stage 7 (they reach the Wi-Fi shim).
6. ✅ The VFS: a VFS lock for the dentry cache, path walks, mounts, change notification, the cwd and ramfs; every
   filesystem operation runs under the VFS lock (`lock_free` tables) or the kernel lock (filesystems.md, "Locking").
   The path calls (`open`, the `stat` family, `access`, `readlink`, `getcwd`, `lseek`) and ramfs reads and writes run
   without the kernel lock; `OCARINA-SCHED-VFS-RACES` checks 4 threads creating, renaming, linking and removing files
   while another flips the cwd, and two readers sharing one file position.
   6b. The disk filesystems (ext4, FAT, exFAT, NTFS) `lock_free` under their volume locks, once the block layer and
   the storage drivers take their own locks (ticket VFS-LOCK). `mount` and `umount2` run without the kernel lock since
   stage 10 (table above): the probes read the disk through the request queues, and the unmount operation locks itself.
   6c. ✅ The other file and filesystem calls (table above): referenced descriptor lookups, the getdents64 position lock,
   the file-lock table lock, inotify under the VFS lock, the timerfd settime lock, epoll_ctl's interest-list spinlock
   and nesting lock, close_range's unshare under `files_lock`, and the last release of the files whose
   operations set `release_lock_free` ("Files without the kernel lock"; `CREATE-SCALING`) (`OCARINA-SCHED-FILE-CALL-RACES`).
7. Device files: DRM and fbdev, ALSA, evdev, USB, block device files, Bluetooth sockets and netlink (the Wi-Fi shim).
   Each driver gets its own lock and its files become `lock_free`. Done: evdev; block device files (the request queues, the storage drivers and the cgroup io controller lock for themselves, [storage.md](../drivers/storage.md#request-queues-h25)).
8. ✅ Memory reclaim (memory.md, "Reclaim"): the reclaim thread starts without the kernel lock (`kernel_thread_start_lock_free`), and it and direct reclaim walk
   the processes under the process lock (the cgroup lock first for a cgroup's reclaim), holding each address space by
   an atomic reference while they scan it; execve and exit swap `process->address_space` under the process lock. Page
   faults no longer take the kernel lock: file pages, swap-in and low memory sleep under the shared space lock, a
   file read takes its filesystem's own lock (or the kernel lock for a disk filesystem that is not `lock_free`), and
   page-cache write-back does the same. `mlock`, `munlock`, `mlockall`, `munlockall`, `mlock2` and `msync` are
   lock-free. The OOM killer chooses and kills under the cgroup and process locks. `OCARINA-SCHED-RECLAIM-RACES` runs
   2 threads through 4 MiB of anonymous memory each in a cgroup at `memory.max` 4 MiB, so reclaim swaps their pages to
   zram while they fault them back, a third compares an ext4 file mapping with the file while dropping its pages, and a
   fourth mlocks, msyncs and munlocks; every page must keep its data and nothing may be OOM-killed. Left: the
   `memory.*` limit writes keep the kernel lock of their cgroupfs operation (`swapoff` followed in stage 10).
9. ✅ Signals: the process lock ("Process lock"). Done: `rt_sigprocmask`, `rt_sigpending` and `sigaltstack`
   (`OCARINA-SCHED-SIGMASK-SCALING`); then every signal call and signalfd, temporary masks in `ppoll` and
   `epoll_pwait`, and `CLOCK_PROCESS_CPUTIME_ID`. `OCARINA-SCHED-SIGNAL-RACES` sends real-time signals from 4 threads
   with `tgkill` and `sigqueue` while `sigaction` flips the action, stops, continues and kills children from one thread
   while another collects them with `waitpid`, and checks that ignored SIGCHLD reaps at once. Delivery on the way
   back to user mode, after a call, an exception or an interrupt, runs without the kernel lock too.
10. Processes: fork and clone, execve, exit and wait, credentials and rlimits, futex priority inheritance (done: the PI lock), then the
    remaining small calls (`uname`, `prctl`, …). Done first: the calls that only read the caller's own thread, and
    descriptor-creating calls (table above), then `uname`, `sethostname`, `setdomainname` and `setns`
    (`OCARINA-SCHED-UTS-RACES`), then `clone(CLONE_THREAD)` and the exit of a thread that is not the last under the
    cgroup lock (`OCARINA-SCHED-CGROUP-RACES`). Then a lock per terminal ("Terminal locks",
    `OCARINA-SCHED-TERMINAL-RACES`); `fork`, `vfork` and `clone` of a process, the last thread's `exit`, `exit_group`,
    `wait4`, `waitid`, the credential calls, `getrlimit`, `setrlimit`, `prlimit64`, `prctl`, `getppid`, `getpgid`,
    `setpgid`, `setsid`, `getsid`, `getrusage` and `times` (table above, `OCARINA-SCHED-PROCESS-RACES`); io_uring
    cancellation at exit takes the kernel lock for itself (`OCARINA-SCHED-IOURING-EXIT-RACES`). Then `personality`,
    `fcntl`, `ioctl` (a file that is not `lock_free` still takes the kernel lock), `unshare` and the socket setup calls,
    with a state lock and a reference count per AF_UNIX socket; the descriptor table grows under its own spinlock
    (`OCARINA-SCHED-SOCKET-RACES`: 3 threads connect to a listener and to one that closes and reopens, every
    connection is accepted once with its value, and `fcntl` and `ioctl` flags stay per descriptor). Then `execve` and
    `execveat`, with `/proc/<pid>` locking itself: a node holds its process by a reference, the generated files are
    written under the process lock and `cmdline`, `environ` and `maps` hold the address space by a reference
    (`OCARINA-SCHED-EXEC-RACES`: children exec three times each with a second thread running while two threads read,
    write and list their `/proc` files). Then `mount`, `umount2`, `swapon` and `swapoff` with one claim per block device
    (`OCARINA-SCHED-MOUNT-RACES`: two threads mount and unmount an ext4 volume while two swap a partition on and off,
    each also trying the other's device). Left, still under the kernel lock:
    - io_uring (`io_uring_setup`, `io_uring_enter`, `io_uring_register`, the ring files and task work): its operations
      call files that are not all `lock_free`, so a ring lock would rank after the kernel lock they take; per-ring
      locks follow once the device files are converted, and then the `needs_kernel_lock` wait entries go away.
11. NT and Mach dispatch, kernel threads (`sched_thread_start` takes the lock), boot and the user exception path
    (done: user-mode exceptions enter without the kernel lock, and user, NT and Mach threads start without it, as do
    the network, ACPI work, orderly power-off and services threads through `kernel_thread_start_lock_free`). The
    services thread reaps and runs the sound cards' service without it (the card list and each card lock themselves);
    only its deferred wakes take it, for io_uring's hooks. Left: the driver threads of stage 7 and ext4's commit
    thread, whose deadline scan relies on the kernel lock against unmount. The reclaim thread starts lock-free (stage 8).
    Then the kernel lock is deleted.
    11a. ✅ NT and Mach calls run without the kernel lock. They have no shared state of their own (per-process handle
    tables, no named objects or ports yet); files go through the VFS lock, and a read from a file that is not
    `lock_free` takes the kernel lock for itself (kernel-hardening.md, ["Locking"](kernel-hardening.md#locking));
    `OCARINA-NT-RACES-OK` runs both `wintest` processes through open, read and close of one file at once.

## EEVDF scheduling (`kernel/sched/sched.c`)
Each CPU has its own run queue. The policy is EEVDF, as in Linux 6.6+:
- **Weights**: nice -20..19 maps to the Linux `sched_prio_to_weight` table (nice 0 = 1024, each step about 1.25x).
  CPU groups compete as one entity each ([CPU groups](#cpu-groups)).
- **Virtual runtime**: a running thread's `vruntime` grows by `runtime * 1024 / weight`. A thread is **eligible** when
  its `vruntime` is not ahead of the queue's weighted average `V`. The check is done without division:
  `(vruntime - zero) * total_weight <= sum((vruntime_i - zero) * weight_i)`.
- **Virtual deadline** = `vruntime + slice * 1024 / weight`, with a 3 ms base slice. The scheduler runs the eligible
  thread with the earliest virtual deadline.
- **Lag**: when a thread blocks, `V - vruntime` is saved (clamped to two slices) and restored on wake-up
  (`vruntime = V - lag`), so sleeping neither earns unlimited credit nor costs a penalty.
- **Wake-up preemption**: a woken thread preempts the running one if it is eligible and its deadline is earlier. Short
  sleepers (interactive programs, input handlers, audio) get low latency this way.
- `sched_yield` moves the caller's deadline forward by one slice.

Everything above works on scheduling entities (`sched_entity_t`): a thread, or a CPU group on one CPU. Each queue
(`sched_queue_t`, Linux `cfs_rq`) keeps its runnable entities, the running one included, in an AVL tree
(`kernel/lib/data_structures/balanced_tree.c`) ordered by virtual deadline. Every node also stores the smallest `vruntime` in its
subtree, so the search for the earliest eligible deadline skips subtrees with no eligible entity.

| Operation | Cost |
|-----------|------|
| enqueue, dequeue, pick next | O(d log n), n = entities per queue on that CPU, d = group depth |
| wake-up, `sched_yield`, nice change | O(log n) plus the CPU choice, O(CPUs) |
| idle steal | O(CPUs) to find the busiest queue, O(n) worst case to find a thread allowed on the thief |
| PID/TID lookup | O(1) average (256-bucket hashes in `process.c`) |

### CPU groups
Each cgroup has a `sched_group_t` (`kernel/sched/sched.h`) linked to its parent's, and every Linux thread points at its
process's group (kernel threads at none).
- **Hierarchy (Linux group scheduling):** a child group has a `sched_group_cpu_t` per CPU: an entity in the parent's
  queue on that CPU (the CPU's root queue for top-level groups) and the queue of its own threads and child groups. The
  root group uses the CPU root queues. A group entity is queued exactly while its queue has entities, so enqueue and
  dequeue walk up until they meet a queue that was already busy. `pick_next` descends from the root queue by EEVDF at
  each level; `account_current` charges the running thread and every group entity above it; wake-up preemption
  compares the two entities that share a queue (Linux `find_matching_se`). A group's share therefore does not grow
  with its thread count.
- **Weight:** a thread's weight is its nice weight. A group entity's weight on one CPU is the group's `cpu.weight`
  split by where its runnable threads are (`weight * runnable here / runnable everywhere`, at least 2: Linux
  `calc_group_shares` with thread counts in place of load), refreshed on enqueue, dequeue and the tick, keeping lag
  and deadline in real time (Linux `reweight_entity`). `sched_set_group` dequeues a thread, moves its pressure counts
  and enqueues it in the new group.
- **Bandwidth (`cpu.max`):** `account_current` adds each run to the group and all its ancestors (`usage_nanoseconds`,
  atomically). A group with a quota also counts the run in its current period under its own spinlock; periods start
  lazily when the group runs. Once the quota is used up, the thread gets a `throttle_deadline` (the period end), the
  tick requests a reschedule, and `scheduler_return_to_user` sleeps it with `sched_block_current` until then; other
  threads of the group stop at their next tick. A thread can overrun by one housekeeping tick (10 ms) per period, and
  it is throttled only on its way back to user mode, never inside the kernel.

### Utilization and the frequency governor (`kernel/sched/utilization.c`)
Each run queue tracks how busy its CPU is, like Linux PELT: time is cut into 1024 µs periods, each period weighs
`y = 0.5^(1/32)` of the next one, so the average (0..1024) halves after 32 ms of idle and reaches 1024 under constant load.
`utilization_update` closes the unfinished period and all whole periods since the last event in O(1): whole half-lives
are shifts, the rest is a 32-entry table of `y^n`. The scheduler updates it at every `schedule()` (accounting the span
before the switch as busy or idle) and at the busy CPU's 10 ms housekeeping tick, then calls the hook installed with
`sched_set_utilization_hook` (Linux `cpufreq_update_util`) on that CPU, with the run queue locked and interrupts off.
The cpufreq governor ([drivers/platform.md](../drivers/platform.md#cpu-frequency-and-thermal)) is that hook, so frequency
changes happen only on scheduler events: an idle CPU has no tick and makes no decision. `sched_request_reschedule(cpu)`
lets other code ask a CPU for one scheduler event (cpufreq uses it for per-CPU setup and new limits).
### Pressure (PSI, `kernel/sched/pressure_group.c`)
Every `sched_group_t` has a `pressure_group_t`. Each thread has `pressure_flags` (runnable, running, memory stall,
I/O stall); a change updates the task counts of its group and every ancestor (the root group is the system).
Enqueue and dequeue set runnable, `switch_to` running, and `sched_pressure_stall_begin/end(resource)` marks a memory
or I/O wait (the block layer for I/O; memory reclaim calls it for memory). The states follow Linux `test_state`, but
over the group's tasks on all CPUs together, not per CPU: CPU some = more runnable than running, CPU full =
runnable and nothing running, memory some = any memory stall, memory full = every running thread stalled, I/O some =
any I/O stall, I/O full = I/O stall and nothing running. Time in each state is summed (`total`), and the 10 s, 60 s
and 300 s averages are updated lazily on read in 2 s periods (Linux `calc_avgs`, `EXP_10s`/`EXP_60s`/`EXP_300s`).

### CPU choice and load balancing
- A woken thread goes back to its previous CPU if that CPU is idle, otherwise to any idle CPU it may use, otherwise to
  the allowed CPU with the fewest runnable threads. A remote CPU gets a reschedule IPI (vector 0xF1).
- An idle CPU steals one waiting thread (searching through the group queues) from the busiest queue before it halts.
- A busy CPU whose queue has waiting threads kicks one idle CPU at its housekeeping tick.
- `sched_setaffinity` / `sched_getaffinity` use a real 64-CPU mask (`thread->affinity_mask`). A running thread that
  loses its CPU migrates at its next switch (`migrate_after_switch`).

- **cpuset** (cgroup v2 controller, `kernel/compatibility/linux/cgroup/controllers/cgroup_cpuset.c`): a thread has two masks, `affinity_mask` (what
  `sched_setaffinity` set) and `cpuset_mask` (`cpuset.cpus.effective` of its cgroup, set by `sched_set_cpuset` when the thread
  starts, its process migrates or the effective CPUs change). It may run where both agree (`sched_thread_cpus`);
  `sched_getaffinity` reports that, and `sched_setaffinity` is `EINVAL` when the mask names no CPU of the cpuset. The
  effective CPUs of a cgroup are its `cpuset.cpus` among the CPUs its parent keeps, or all of the parent's when empty
  or disjoint. A partition root (`cpuset.cpus.partition` `root` or `isolated`) takes its `cpuset.cpus` out of the parent
  (the real root included, which always keeps one CPU) and its siblings; a partition that cannot hold shows
  `root invalid (<reason>)` and acts as a member. Every change recomputes the subtree top-down (`subtree_recompute`) and
  moves threads off CPUs they lost like any affinity change. `isolated` is the same as `root` here: load balancing only
  looks at the allowed masks. `cpuset.mems` accepts only node 0. CPUs are not taken offline by cgroups; a CPU that comes
  online after boot is in the root cgroup's mask but not in already narrowed ones.

There is no periodic rebalancing between busy CPUs yet; wake-up placement and idle stealing cover the common cases.

### Wake-up protocol
`sched_wake` sets `wakeup_pending` first, then takes the run queue locks. A thread that is still on its way into
`schedule()` (state already `THREAD_BLOCKED`, `on_cpu` still set) sees the permit and does not sleep, so a wake-up is
never lost. The run queue lock is held across `context_switch` and released by the incoming thread
(`finish_switch`), which also clears the outgoing thread's `on_cpu`. A thread is only freed after it is `THREAD_DEAD`
and off every CPU: see Thread teardown.

### Thread teardown
A dying thread sets `THREAD_DEAD` and switches away (`thread_exit`). The incoming thread's `finish_switch` clears the
dead thread's `on_cpu` and then pushes it onto a lock-free finished list (Linux `finish_task_switch`); the kernel
services thread (`KERNEL_SERVICE_REAP`) frees it without the kernel lock: a Linux thread's teardown takes the process
lock, its files lock for themselves, and an NT or Mach process has a single thread nobody else frees. Every process ends in `process_release`
(personality hook, user pages and page tables, PCB): kernel, NT and Mach processes with their last freed thread.
A Linux process is reference-counted (one reference for its zombie, one per thread not yet freed); its address space
goes with its last freed thread, when no CPU can still have its page map loaded (Linux `mmdrop`). `execve` kills the other threads and waits on
`thread_released` until they are freed; a second concurrent `execve` gets `-EAGAIN` (Linux `de_thread`).

### Wait queues, timers and IPIs
Wait-queue entries live on the waiter's stack. Exclusive waiters queue at the tail and `wait_queue_hand_off` wakes
only the first one with the resource granted, so a sleep-lock release wakes one waiter in FIFO order.
`timer_event_cancel` also waits for an `expire()` running on another CPU (Linux `del_timer_sync`), so never call it
from `expire()`. `local_apic_send_ipi` writes the ICR with interrupts off (an interrupt between the two xAPIC writes
would redirect the IPI). `system_timer_delay_microseconds` is the one short delay (TSC clock after calibration,
port 0x80 before), used by `poll.h` and the Linux driver shim.

### Preemption and the interrupt flag
The kernel is not preemptible. A thread is preempted when it returns to ring 3 (syscall or interrupt return), when
it blocks, and when it yields. `context_switch` (`kernel/sched/context_switch.asm`) pushes RFLAGS, then rbx, rbp and
r12-r15, saves the stack pointer, loads CR3 only if it changes, and pops the same set from the new stack. So a
thread resumes with its own interrupt flag; new threads start with interrupts off and enable them in `sched_thread_start`. At boot,
`sched_self_test()` switches between two threads with different interrupt flags and prints
`[SCHED] self-test: interrupt flag kept per thread across context switches`. The old virtio-gpu workaround for the
leaked flag is gone. virtio-gpu commands now sleep on the queue interrupt, with up to 16 commands in flight (see below).

## TLB shootdown (`kernel/hal/cpu/smp/tlb.c`)
`tlb_shootdown_range(pagemap, start, end)` flushes the range locally if the page map is active, then sends vector 0xF2 to
every other online CPU that is not idle and spins until each has flushed (only if its CR3 matches): `invlpg` per page up
to 33 pages, a CR3 reload above that (Linux `tlb_single_page_flush_ceiling`). Idle CPUs run
the kernel page map, so they need no IPI. `tlb_shootdown_kernel()` is for kernel-half changes that every page map
shares: every other online CPU, idle ones included, reloads CR3 (kernel stacks are mapped without the global bit). It
runs once per 32 freed kernel stacks; `tlb_shootdown_kernel_range` does the same for one range (`iounmap`).
`address_space.c` batches its PTE changes and calls `tlb_shootdown_range` once per batch for `munmap`, `mprotect`,
`madvise`, `msync`, `mremap` and exit, and once per page for
the page-fault handler. The spin is bounded by one IPI round trip. A dying process and `execve` switch to another page
map before the old one is freed.

## Tickless time
### Clock source (`kernel/hal/platform/time/system_timer.c`)
`system_timer_nanoseconds()` is the monotonic clock. At boot the PIT runs at 100 Hz for 10 ticks (100 ms) while the
kernel reads the TSC, the HPET and the LAPIC timer at each edge, then the PIT is masked for good.
- Clock source: the TSC if it is invariant (CPUID 0x80000007 EDX bit 8), otherwise the 64-bit HPET main counter
  (`kernel/hal/platform/time/hpet.c`), otherwise the TSC anyway. Counts convert to nanoseconds with a 32.32 fixed-point factor.
- `CLOCK_REALTIME` = monotonic + an offset read once from the CMOS RTC (`kernel/hal/platform/time/rtc.c`, BCD and 12-hour formats,
  read twice until two reads match).
- CPU time uses `system_timer_cpu_clock()` (Linux `local_clock`): the TSC in nanoseconds, even when the HPET is the
  clock source. It is only steady on one CPU, which is all CPU time needs: a run starts and is charged on the same
  CPU. Every system call charges user and system time, and an HPET read is a slow device access (in QEMU it takes the
  emulator's global lock), so with the HPET there the lock-free calls would not scale.
- `tick_count` (10 ms units) is derived from the clock for older code (`linux_sleep`, poll and futex timeouts).
- `system_timer_resynchronize()` re-reads the clock base and the RTC offset; boot uses it. S3 uses
  `system_timer_suspend`/`system_timer_resume`: the monotonic clock continues from where it stopped, the wall clock and
  `CLOCK_BOOTTIME` move on by the RTC time spent asleep ([drivers/sleep.md](../drivers/sleep.md)).

Boot prints, for example, `[TIMER] TSC 3401 MHz not invariant, clock source HPET, one-shot LAPIC timer in count mode,
no ARAT`. QEMU without `-cpu host` does not report an invariant TSC, so the HPET is the clock there.

### One-shot timer and timer queues (`kernel/sched/timer.c`)
There is no periodic tick. Each CPU's LAPIC timer is one-shot, in TSC-deadline mode when CPUID.1:ECX bit 24 says so,
otherwise in count mode (32-bit count, re-armed if the deadline is further away). Each CPU has a timer queue (AVL tree
by deadline, own spinlock). `timer_event_arm()` queues on the calling CPU, `timer_event_cancel()` works from any CPU.
The interrupt runs the expired events (callbacks outside the lock), then programs the earliest of:
- the next timer event on this CPU,
- the end of the running thread's slice,
- a 10 ms housekeeping tick, only while a thread runs or `kmain` still runs boot code (runtime accounting, `tick_count`).

An idle CPU programs only its next timer event and halts. Sleeps (`nanosleep`, `clock_nanosleep`, `linux_sleep_until`)
arm the thread's own `sleep_timer`, so they wake within the timer interrupt latency instead of the next 10 ms tick.

**ARAT**: `CPUID.06H:EAX[2]` says whether the LAPIC timer keeps running in deep C-states. Without ARAT the timer
stops from C2 on (Linux `lapic_timer_check_state`), so the idle driver drops those states; an HPET broadcast timer
would bring them back (not done yet). The boot line reports which case applies.

### Idle states (`kernel/hal/cpu/power/cpu_idle.c`, `kernel/hal/platform/acpi/devices/acpi_processor.c`)
Like Linux `acpi_idle`, the states come from ACPI:
- At boot every processor object (`Processor` or `ACPI0007`) gets the OS capabilities through `_OSC` (processor UUID
  `4077A616-...`), else `_PDC`: Linux's `arch_acpi_set_proc_cap_bits` (SMP C-states, FFH C1 and C2/C3 when MWAIT
  exists, EST and HWP bits for PWR-5), so the firmware hands out its MWAIT states.
- `_CST` of the first processor lists the states. A Fixed Hardware register with the Intel native class
  (bit width 1, bit offset 2) is MWAIT with the hint in the address, kept only if CPUID leaf 5 lists that sub-state.
  A C1 of another kind is `hlt`. A C2 in system I/O is entered by reading the port, then the PM timer (Linux
  `acpi_idle_do_entry`); I/O C3 needs bus-master arbitration control (pre-2008 chipsets) and is skipped. Without
  `_CST`, or without a C1 in it, C1 is `hlt` ("ACPI HLT"). States without ARAT stop at C1 (above).
- MWAIT monitors the CPU's `reschedule_requested` word, so a wake-up store ends the wait without an interrupt. With
  the interrupt break-event extension (`CPUID.05H:ECX[1]`) MWAIT waits with interrupts off, as Linux does.

**Governor**: `sched_idle()` passes the deadline `timer_program_current_cpu()` just set. The predicted idle time is
the time to that event, cut to twice the CPU's moving average of recent idle periods (1/8 weight for the newest, the
menu governor's correction for device interrupts that end idle early). The deepest state whose target residency
(2 x exit latency, Linux's `latency_factor`) fits is entered; the scan is over at most 8 states.

**Statistics** in Linux's layout: `/sys/devices/system/cpu/cpuN/cpuidle/stateK/{name,desc,latency,residency,usage,time}`
(time in microseconds, usage and time read live) and `/sys/devices/system/cpu/cpuidle/{current_driver,current_governor_ro}`
(`acpi_idle`, `menu`). QEMU has no `_CST` and TCG no MWAIT, so it shows `C1 (ACPI HLT)`; the step-18 test SSDT adds an I/O C2. Not done
yet: Intel per-model tables (`intel_idle`, for firmware without `_CST`), `_LPI`, HPET broadcast, package C-state
residency counters.

### CPU frequency
One implementation: the schedutil governor, the HWP, CPPC and `_PSS` drivers, the energy preference that follows the AC adapter
and the thermal limits are in [drivers/platform.md](../drivers/platform.md#cpu-frequency-and-thermal) (`kernel/hal/platform/cpu_frequency*.c`).

### Measured (QEMU q35, 4 CPUs, TCG)
- Before: a 100 Hz periodic LAPIC tick on the bootstrap CPU, always on; APs were never used.
- After, with interrupt-driven drivers and the event-driven kernel services thread (S7), step-4 machine (NVMe, SATA,
  virtio-blk, three NICs, xHCI keyboard and mouse, HDA), GUI processes disabled: 0 timer interrupts and 0 device
  interrupts on all 4 CPUs over 60 s of idle. The only wakeups were the injected key presses.
- Same machine with the GUI on: about 190 timer interrupts, 470 reschedule IPIs and 950 context switches per second.
  All of it is userspace: the setup wizard renders in a loop (render, commit, `sched_yield`, no blocking wait) and the
  compositor polls with a 16 ms timeout.
- `nanosleep(1 ms)`: never early, average 1.22-1.33 ms on a quiet host, single outliers up to 9 ms while `make test`
  runs all its QEMU boots at once (step-10 bound: median under 2 ms).
- Nice 0 against nice 10 on one CPU: 7.3-8.6 : 1 (ideal 9.3 : 1).

## Lock order
Take locks in this order; never the reverse.
1. **Kernel lock** (sleeping; thread context only; never inside a spinlock or an interrupt handler).
   Then an open file's **position lock** (getdents64 copies to user memory under it), the **epoll nesting lock** and
   the **epoll instance mutexes** (an instance before the instances it watches; `epoll_wait` copies out under its
   mutex), the **PI lock** (`synchronization/futex/futex_priority_inheritance.c`; it reads and writes PI words under it),
   the **syslog lock** (`system/log/kmsg.c`; lines are copied to user memory under it), an AF_UNIX socket's **state
   lock** (a connecting socket's before its listener's; bind creates the socket file under it, and a listener's close
   detaches the queued connections under it, taking their **connection mutexes**), an **address-space lock** (sleeping reader-writer, `kernel/lib/locks/read_write_lock.h`; one space at a time, except
   reclaim, which only try-locks the others), then the **network lock**, the **VFS lock** (both recursive mutexes,
   `kernel/lib/locks/recursive_lock.h`; filesystems.md, "Locking"), then the filesystem **volume locks**, the
   **terminal locks** (one terminal at a time, "Terminal locks"), the **cgroup lock** (recursive, "Cgroup lock"), the **process lock** (recursive, "Process lock"), the **swap lock** (memory.md, "Swap") and last the storage drivers' sleeping locks (AHCI port error lock, NVMe admin and recovery locks, the ATA channel lock, the cgroup `io_lock`, then the block registry lock; all sleeping, thread context only). `block_file_lock` is a leaf spinlock; the block request queues take no lock of their own beyond atomics and wait queues ([storage.md](../drivers/storage.md#request-queues-h25)). The **file-lock table lock**
   (linux-abi.md, "File locks") and each timerfd's **settime lock** are sleeping leaves: only spinlocks and the timer
   queue are taken under them. Sleeping drops the kernel lock but keeps the others, so a page fault
   that takes only an address-space lock never waits for the kernel lock while it holds one, and a file page fault
   may take the kernel lock for a filesystem that is not `lock_free` while it holds its space lock. Reclaim adds no
   lock: an allocation may reclaim under an address-space, VFS or volume lock, and reclaim then takes the cgroup lock
   (a cgroup's reclaim, the OOM killer), the process lock (the process walk), only try-locks address spaces and drops
   both before it scans or frees one (memory.md, "Reclaim"). NT and Mach calls add no
   lock: they take the VFS lock, or the kernel lock first for a file that is not `lock_free` (kernel-hardening.md,
   "Locking").
   The Linux driver shim's **Linux lock** (sleeping, `kernel_bridge.c`) comes after the kernel lock, the network lock and
   the address-space locks: Linux code holds it while it runs and drops it around sleeps, user copies and network-lock
   calls ([linux-driver-compatibility.md](../drivers/linux-driver-compatibility.md#threads-and-the-linux-lock)).
2. **Driver and subsystem spinlocks** (`keyboard_lock`, `motion_lock`, `identifier_lock` for the PID/TID hash,
   `counts_lock` for the per-user counts, the AHCI port lock and NVMe queue locks, which interrupt handlers take with interrupts off).
3. **Wait queue lock** (`wait_queue_t.lock`).
4. **Run queue locks**. Two at once are taken by address order (`run_queue_lock_pair`).
5. **Timer queue lock** (per CPU). Two at once (CPU offline) are taken by address order.
6. **TLB shootdown lock**, kernel-lock guard (`kernel_lock.c`), the clock lock (`clock_lock` in `system/time.c`), epoll's file-interest lock (`file_interests_lock`), CPU group and pressure locks (`sched_group_t.lock`, `pressure_group_t.lock`, inside the run
   queue lock) and other leaf locks: nothing is taken inside them.

All spinlocks that an interrupt handler takes use `spinlock_acquire_save` (interrupts off). `wait_queue_wake_all` and
`sched_wake` may be called from interrupt handlers; `wait_queue_wait`, `sched_block_current` and the kernel lock
may not.

## CPU offline and online
Used by S3 ([drivers/sleep.md](../drivers/sleep.md)); the bootstrap CPU never goes offline.

**Offline** (`sched_cpu_offline`, `kernel/sched/sched.c`, called in thread context):
1. The CPU's bit leaves `scheduler_cpu_mask`, so `select_cpu`, stealing and `schedule` stop giving it threads; its
   bit is set in `offline_requested_mask` and it gets a reschedule IPI. The thread running there is preempted and
   lands in its own queue.
2. In its idle loop (interrupts off) the CPU claims the request (atomic fetch-and, so only one side acts), moves every
   queued thread through `place_thread` (which retries if the CPU it chose left meanwhile) and every timer event to the
   bootstrap CPU (`timer_migrate_cpu`: both timer queue locks in address order, deadlines unchanged), then sends the
   bootstrap CPU a reschedule IPI so it reprograms its timer.
3. `smp_offline_current_cpu` stops its LAPIC timer, leaves `per_cpu_online_mask` under the TLB shootdown lock
   (`tlb_leave_current_cpu`, interrupts briefly on while it waits for the lock so a shootdown in progress can finish;
   none targets it afterwards), wakes the waiter and halts with interrupts off. Only INIT gets it out.
4. The caller waits on a wait queue for the online bit to clear, at most 1 s. If the CPU never claimed the request it
   stays online and the call returns `EBUSY`; once claimed it always finishes.

**Online** (`smp_cpu_online`): INIT, STARTUP twice through the real-mode trampoline
(`kernel/hal/cpu/smp/real_mode_trampoline.c`), straight to long mode on the CPU's old stack. The CPU loads the
bootstrap CPU's saved control state (CR0, CR4, EFER, XCR0, PAT, MTRRs), runs the normal AP start path
(`cpu_resume_current`, LAPIC and timer, `sched_idle`) and sets its bits again. A thread pinned only to an offline CPU
waits in no queue on a CPU it may not use: `place_thread` puts it on an online CPU for the time being.

On resume the bootstrap CPU's clock is re-based (`system_timer_resume`) before any AP comes back.

## Known risks and gaps
- Linux blocking (`kernel/compatibility/linux/process/wait.c`) is still separate from `wait_queue_t`; it is protected by the kernel lock,
  and the merge (docs/kernel/linux-abi.md) is part of the Linux ABI track.
- `timerfd`, `poll`, `epoll_wait`, `futex` timeouts still round to 10 ms ticks; only sleeps use the timer queues.
- No periodic balancing between busy CPUs, no NUMA or SMT awareness, no `SCHED_FIFO`/`SCHED_RR`. Group entity
  weights on other CPUs are refreshed only by their own enqueues, dequeues and ticks.
- Utilization is not frequency-invariant (no APERF/MPERF scaling) and is per CPU, not per task: a thread that migrates
  does not carry its history, so the new CPU ramps up over a few tens of milliseconds.
- Storage drivers sleep on interrupts, so the kernel lock is dropped in the middle of a disk request. The shared
  buffers have their own sleeping locks (`kernel/lib/locks/sleep_lock.h`): one per mounted ext4, FAT and exFAT volume (held
  for a whole VFS operation, NTFS has one too); each block request carries its own bounce pages, so the block layer
  needs no buffer lock ([storage.md](../drivers/storage.md#request-queues-h25)). The dentry cache is guarded by the VFS lock, which stays held across those sleeps; the page cache uses a spinlock. virtio-gpu commands sleep on the
  queue interrupt too; each has its own command slot, so they need no lock of their own (the kernel lock guards the
  free slots and the ring). DRM takes its own sleep locks (per-file `context_lock`, device `mode_lock`) and
  reference-counts GEM objects across every sleep ([drivers/graphics.md](../drivers/graphics.md))..
  Each ALSA card has a sleep lock (`sound_card_t.lock`, taken by its ioctls, poll, open, close and service pass,
  dropped while a PCM call waits for a period), and each HDA controller one for its verbs (innermost, taken inside the
  card lock) ([drivers/audio.md](../drivers/audio.md)).
- Serial output from several CPUs can interleave (interrupt and exception paths print without the kernel lock).
