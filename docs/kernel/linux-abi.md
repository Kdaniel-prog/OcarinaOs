# Linux ABI (phase H5)

The Linux personality runs unmodified static x86_64 Linux programs: glibc and musl binaries, busybox, and the
userspace compositor and setup client. The code is in `kernel/compatibility/linux/`. Struct layouts, flags and errno values come from
the Linux x86_64 UAPI headers. They live in `kernel/compatibility/linux/linux_uapi.h`, and nothing there is invented.

`make test` step 6 boots a QEMU `pc` machine with two IDE disks: an ext4 disk (busybox, the ABI test, an autostart
script) and a FAT32 disk. `tools/test/linux_abi/linux_abi_test.c` is built with glibc `-static` when the test runs and prints one
`OCARINA-ABI-<AREA>-OK` line per area. See [testing.md](../testing.md).

## Layout
| File | Contents |
|------|----------|
| `syscall.c` | Entry from `syscall_entry` with a `trap_frame_t`. Routes NT and Mach by personality, otherwise uses the Linux table (`SYSCALL(table, number, handler)`). Delivers pending signals on the way out. |
| `task.c/h` | `linux_process_t` (pid, pgid, sid, credentials, fd table, address space, signal actions, children) and `linux_thread_t` (tid, signal mask, clear_child_tid, robust list, wait entry, futex waiter). `linux_spawn` starts a program from a VFS path. |
| `process_syscalls.c` | clone/clone3/fork/vfork, execve/execveat, exit/exit_group, wait4/waitid, ids, pgid/sessions, arch_prctl, set_tid_address, prctl |
| `accounting.c/h`, `process_information.c`, `process_filesystem.c/h`, `system_statistics.c/h` | CPU time, faults, switches and RSS per thread and process; getrusage and times; `/proc/<pid>/*`, `/proc/stat`, `/proc/uptime` ([process-management.md](process-management.md)) |
| `terminal.c/h`, `pseudoterminal.c/h` | line discipline, sessions, controlling terminals, job-control signals; `/dev/ptmx`, `/dev/pts/N`, `/dev/tty` ([process-management.md](process-management.md#terminals-sessions-and-pseudoterminals-terminalc-pseudoterminalc)) |
| `namespace.c/h`, `uts_namespace.c`, `ipc_namespace.c` | namespace kinds, `/proc/<pid>/ns` and nsfs, `unshare`, `setns`, UTS names ([process-management.md](process-management.md#namespaces-namespacec-uts_namespacec-ipc_namespacec)) |
| `user_counts.c/h` | per-user thread and queued-signal counts for `RLIMIT_NPROC` and `RLIMIT_SIGPENDING` |
| `exec.c`, `elf_loader.c/h` | execve: `#!` scripts, ELF64 static and `PT_INTERP` (dynamic loader) images, `/proc/self/exe` (busybox runs its applets through it), the initial stack with argv/envp/auxv |
| `address_space.c/h`, `memory_syscalls.c` | Memory regions, demand paging, copy-on-write fork. mmap/munmap/mprotect/mremap/brk/madvise/msync. |
| `signal.c` | sigaction, masks, pending `siginfo`, delivery with an `rt_sigframe` (`ucontext` + FXSAVE area), sigreturn, sigaltstack, kill/tkill/tgkill, default actions |
| `futex.c` | FUTEX_WAIT/WAKE/WAKE_OP/REQUEUE/CMP_REQUEUE/WAIT_BITSET/WAKE_BITSET (private and shared) on 256 hashed buckets, `futex_waitv`, robust list cleanup (`FUTEX_OWNER_DIED`) at exit and exec; `futex.h` holds the internals shared with `futex_priority_inheritance.c` (LOCK_PI/LOCK_PI2/TRYLOCK_PI/UNLOCK_PI/WAIT_REQUEUE_PI/CMP_REQUEUE_PI) |
| `cgroup.c/h`, `cgroup_filesystem.c`, `cgroup_controllers.c`, `cgroup_io.c`, `cgroup_memory.c`, `cgroup_cpuset.c`, `cgroup_internal.h` | cgroup v2: the hierarchy and membership, the cgroup2 filesystem at `/sys/fs/cgroup` and `/proc/self/cgroup`, freezing, delegation, cgroup namespaces, the cpuset, cpu, io, memory and pids controllers ([cgroup v2](#cgroup-v2)) |
| `inotify.c` (with `kernel/vfs/notify.c`) | `inotify_init1`, `inotify_add_watch`, `inotify_rm_watch` ([inotify](#inotify)) |
| `filesystem_information.c/h` | `statfs`, `fstatfs`, `/proc/self/mountinfo` and `/proc/mounts` ([statfs and mounts](#statfs-and-mounts)) |
| `ntsync.c/h` | `/dev/ntsync` (char 10:125), Wine's NT synchronization objects ([ntsync](#ntsync)) |
| `fd.c/h` | Open file descriptions (`open_file_t`, Linux `struct file`: vnode and dentry references, offset, flags; shared by `dup`, `fork` and `SCM_RIGHTS`), growable fd tables with `FD_CLOEXEC` ([Descriptor table](#descriptor-table)), `fd_get_reference` for syscalls that sleep, `file_wait_ready` |
| `file_syscalls.c` | Files and directories over the VFS, `*at` calls, statx, getdents64, sendfile, copy_file_range, `/proc/self/{exe,cwd,fd/N}` links |
| `filesystem_syscalls.c` | mount (block device nodes only, [installer.md](../desktop/installer.md#mountmount2)), statfs, fstatfs, fallocate, fadvise64, readahead, sync_file_range ([filesystems.md](filesystems.md#volume-statistics-and-space-calls)) |
| `process_files.c` | `/proc` files of the Linux personality: `/proc/self/status`, `/proc/self/oom_score`, `/proc/self/oom_score_adj`, `/proc/pressure/memory` (PSI triggers), `/proc/sys/vm/{swappiness,overcommit_memory,overcommit_ratio}`, `/proc/swaps` |
| `out_of_memory.c` | the OOM killer: badness, SIGKILL to the victim, the wait for its address space ([memory.md](memory.md#out-of-memory)) |
| `pipe.c/h`, `unix_socket.c/h`, `socket_syscalls.c`, `socket_family.c`, `socket.h` | 16 KiB pipes (writes up to `PIPE_BUF` = 4096 bytes are atomic; the write end polls writable with 4096 bytes free, as on Linux); AF_UNIX stream sockets with `SCM_RIGHTS` (files tied to their message) and filesystem-bound names; generic socket syscalls that dispatch to a socket family ([Sockets](#sockets)) |
| `inet_socket.c/h`, `tcp_socket.c`, `network_ioctl.c`, `rtnetlink_ipv6.c` | AF_INET and AF_INET6 families (UDP and raw, TCP) over `kernel/net`, `SIOCGIF*`/`SIOCSIF*` ioctls ([network-stack.md](network-stack.md)) |
| `poll_syscalls.c`, `event_syscalls.c` | poll/ppoll/select/pselect6/epoll; eventfd/eventfd2, timerfd, memfd_create and memfd seals ([memfd seals](#memfd-seals)) |
| `signalfd.c/h` | signalfd/signalfd4 ([signalfd](#signalfd)) |
| `reboot_syscalls.c` | reboot (restart, halt, power off, `LINUX_REBOOT_CMD_KEXEC`) and kexec_load with Linux's checks and errno values ([crash-capture.md](crash-capture.md)) |
| `io_uring.c`, `io_uring_submit.c`, `io_uring_operations.c`, `io_uring_resources.c`, `io_uring_uapi.h` | io_uring_setup/enter/register, the shared rings, submission with links, the operations, fixed files and buffers (see [io_uring](#io_uring)) |
| `time.c`, `system_syscalls.c` | clocks, nanosleep, clock setting and NTP adjustment; uname, sysinfo, per-process rlimits, getrandom (ChaCha20 generator, [kernel-hardening.md](kernel-hardening.md#random-numbers-sec-5)) |
| `umip.c` | SGDT/SIDT/SMSW emulation under UMIP, like Linux |
| `scheduler_syscalls.c` | sched_yield, affinity, getcpu, nice; the signal check for interrupt returns ([scheduler.md](scheduler.md)) |
| `kmsg.c/h` | `/dev/kmsg` and syslog(2) over the kernel log ring ([logging.md](logging.md#devkmsg-and-syslog2)) |
| `wait.c/h` | The block and wake primitive (see Blocking) |

## Syscall coverage
| Area | Syscalls | Status |
|------|----------|--------|
| Threads | clone (CLONE_VM/FS/FILES/SIGHAND/THREAD/SETTLS/PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID/VFORK/PARENT; SYSVSEM, PTRACE, UNTRACED, DETACHED and IO are accepted; CLONE_NEWUTS, CLONE_NEWIPC and CLONE_NEWCGROUP create namespaces; other namespace and pidfd flags fail with `EINVAL`), clone3 (also `CLONE_INTO_CGROUP` and `CLONE_CLEAR_SIGHAND`: handlers reset as at exec, `EINVAL` with CLONE_SIGHAND; `set_tid` gives `EPERM`; legacy clone keeps only the low 32 flag bits), set_tid_address, gettid, arch_prctl (ARCH_SET_FS/GET_FS/SET_GS/GET_GS; the user GS base is saved per thread, inherited by clone and fork, cleared by exec, and sits in `MSR_KERNEL_GS_BASE` while the kernel runs), set/get_robust_list, exit, exit_group, tkill, tgkill | done |
| Futex | futex: WAIT, WAKE, WAKE_OP, REQUEUE, CMP_REQUEUE, WAIT_BITSET, WAKE_BITSET, LOCK_PI, LOCK_PI2, TRYLOCK_PI, UNLOCK_PI, WAIT_REQUEUE_PI, CMP_REQUEUE_PI, with and without FUTEX_PRIVATE_FLAG; futex_waitv (449) | done; PI futexes hand the lock over but do not boost priority yet (S2) |
| Processes | fork, vfork, execve, execveat, personality (ADDR_NO_RANDOMIZE), wait4, waitid (`__WALL`, `__WCLONE`, WNOHANG, WUNTRACED, WCONTINUED), pause, unshare, setns, getpid, getppid, setpgid, getpgid, getpgrp, setsid, getsid, umask, prctl (PR_SET_NAME/GET_NAME, and OcarinaOs `PR_OCARINA_SET_NO_NETWORK`/`GET_NO_NETWORK`: a process tag that makes IP `connect` and addressed sends fail with `EACCES`, see [network-stack.md](network-stack.md#packet-filter)), getrusage | done |
| Scheduling | sched_yield, sched_setaffinity, sched_getaffinity (real 64-CPU masks), getcpu, getpriority, setpriority (nice per thread, EEVDF weights) | done; no SCHED_FIFO/SCHED_RR |
| Credentials | getuid/getgid/geteuid/getegid, setuid/setgid/setreuid/setregid/setresuid/setresgid, getresuid/getresgid, setfsuid/setfsgid, getgroups/setgroups, capget/capset, prctl (PR_CAPBSET_*, PR_CAP_AMBIENT, PR_*_KEEPCAPS, PR_*_SECUREBITS, PR_*_NO_NEW_PRIVS), set-ID execve, AT_*ID/AT_SECURE | done, Linux semantics and checks ([kernel-hardening.md](kernel-hardening.md#credentials-sec-8)); no file capabilities, no user namespaces |
| File permissions | owner/group/other checks with `CAP_DAC_*`, sticky directories, chmod/fchmod/fchmodat and chown/fchown/lchown/fchownat rules, access with real IDs (`AT_EACCESS`), `SO_PEERCRED`, `SO_PASSCRED`, `SCM_CREDENTIALS` | done ([kernel-hardening.md](kernel-hardening.md#file-permissions-sec-9)); no ACLs |
| Signals | rt_sigaction (SA_SIGINFO, SA_RESTART, SA_NODEFER, SA_RESETHAND, SA_ONSTACK, SA_RESTORER), rt_sigprocmask, rt_sigpending, rt_sigtimedwait, rt_sigsuspend, rt_sigreturn, sigaltstack, kill (pid, 0, -1, -pgid) | done; SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGTRAP from CPU faults; SIGCHLD on child exit |
| Memory | mmap (anonymous, file, MAP_SHARED, MAP_SHARED_VALIDATE, MAP_PRIVATE, MAP_FIXED, MAP_FIXED_NOREPLACE, MAP_GROWSDOWN, MAP_NORESERVE; other flags are ignored), munmap, mprotect, mremap (moves page table entries; MREMAP_MAYMOVE, MREMAP_FIXED, old_length 0 for shared mappings), brk, madvise (MADV_DONTNEED drops the pages of every region in the range, MADV_FREE frees clean private pages under pressure; other advice is accepted), msync (MS_SYNC, MS_ASYNC, MS_INVALIDATE), mlock/munlock/mlock2/mlockall/munlockall ([memory.md](memory.md#giving-memory-back)), swapon/swapoff (block devices with a `mkswap` header, [memory.md](memory.md#swap)) | done; copy-on-write fork, private file pages shared through the page cache, shared disk-file mappings written back by msync and fsync |
| Files | read, write, pread64, pwrite64, readv, writev, preadv, pwritev, open, openat, creat, close, close_range (`CLOSE_RANGE_CLOEXEC`, `CLOSE_RANGE_UNSHARE`), lseek, stat, fstat, lstat, newfstatat, statx, access, faccessat, faccessat2, getdents64, truncate, ftruncate, mkdir(at), rmdir, unlink(at), rename(at/at2), symlink(at), readlink(at), chdir, fchdir, getcwd, utimensat, statfs, fstatfs, sendfile, copy_file_range, fallocate, fadvise64, readahead, sync_file_range, sync, syncfs, fsync, fdatasync, ioctl (TCGETS, TIOCGWINSZ, FIONBIO, FIOCLEX, FIONCLEX, FIONREAD), chmod/fchmod/fchmodat, chown/lchown/fchownat | done; `pread`/`pwrite`/`preadv`/`pwritev` never move the shared file offset (`pwrite` appends on `O_APPEND` files, as on Linux); paths keep `..` until the walk has resolved the symlinks before it, and the cwd is stored as the canonical name of its dentry, with a reference on the dentry itself (Linux `fs->pwd`), so `umount2` sees the volume busy; a last component of `.` or `..` gives the Linux errors (`rmdir`: EINVAL/ENOTEMPTY, `unlink`: EISDIR, create: EEXIST, rename: EBUSY); `rename` refuses a directory into its own subtree (EINVAL) and mismatched types (ENOTDIR/EISDIR); `stat`/`statx` report `st_rdev` for device nodes (DRM 226:0 and 226:128); modes and owners are kept in memory only, nothing checks them; the sync calls write the filesystem back and flush the disk cache ([filesystems.md](filesystems.md#durability-and-corrupt-disks)) |
| Descriptors | dup, dup2, dup3, fcntl (F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_GETLK, F_SETLK, F_SETLKW, F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW), flock, pipe, pipe2 | done; locks see [File locks](#file-locks) |
| Events | poll, ppoll, select, pselect6, epoll_create(1), epoll_ctl, epoll_wait, epoll_pwait, epoll_pwait2, eventfd, eventfd2 (EFD_SEMAPHORE, EFD_NONBLOCK, EFD_CLOEXEC), timerfd_create/settime/gettime (TFD_TIMER_ABSTIME), memfd_create | done; an epoll interest belongs to the open file and goes away with its last release (Linux `eventpoll_release`); nesting loops and more than 4 levels give `ELOOP`; EPOLLET reports a ready file again only after new I/O (a global I/O sequence, so an unrelated event can repeat an edge); EPOLLONESHOT. All waiters still share one I/O wait queue (REV-6) |
| io_uring | io_uring_setup, io_uring_enter (GETEVENTS, EXT_ARG), io_uring_register (files, buffers, eventfd, probe); 20 ops incl. linked SQEs, fixed files and buffers, provided buffers, multishot accept/poll/recv, cancel, link timeouts | done ([io_uring](#io_uring)); no SQPOLL, IOPOLL, ring-based buffers, `uring_cmd`, zero-copy send (those fail like an older kernel) |
| Sockets | socket, socketpair, bind, listen, accept, accept4, connect, sendto, recvfrom, sendmsg, recvmsg, sendmmsg, recvmmsg (MSG_WAITFORONE), shutdown, getsockname, getpeername, setsockopt, getsockopt | AF_UNIX stream done; AF_INET and AF_INET6 `SOCK_STREAM` (TCP), `SOCK_DGRAM` (UDP), `SOCK_RAW` done ([Sockets](#sockets)); AF_NETLINK `NETLINK_ROUTE` and `NETLINK_GENERIC` (`nlctrl`, `nl80211` from the Linux driver shim) done, uevent sockets without a producer (COMPAT-2) ([Sockets](#sockets)) |
| Kernel log | syslog (actions 0-10), `/dev/kmsg` read, write and poll | done; no `lseek` on `/dev/kmsg` ([logging.md](logging.md#devkmsg-and-syslog2)) |
| Time | clock_gettime (MONOTONIC, REALTIME, BOOTTIME, *_RAW, *_COARSE, PROCESS/THREAD_CPUTIME_ID), clock_getres, clock_nanosleep (TIMER_ABSTIME), nanosleep, gettimeofday, time, clock_settime, settimeofday, adjtimex, clock_adjtime | done; nanosecond clocks, sleeps wake within about 0.3 ms; `clock_gettime`, `gettimeofday`, `time` and `getcpu` also in the [vDSO](#vdso). Setting the clock needs uid 0 (`EPERM` otherwise). adjtimex keeps the NTP fields (status, frequency, errors, time constant, TAI): `ADJ_SETOFFSET` and `clock_settime` step the clock, `ADJ_FREQUENCY` changes its rate (at most 500 ppm), `ADJ_TICK` the second length, `ADJ_OFFSET_SINGLESHOT` slews at 500 ppm. `ADJ_OFFSET` with `STA_PLL` runs Linux's NTP discipline (`kernel/time/ntp.c`): the offset becomes a phase that decays by `phase >> (SHIFT_PLL + time_constant)` each second, the PLL adds `offset * interval` to the frequency, and the FLL (`STA_FLL`, or intervals over 2048 s) adds `offset / interval` (`STA_MODE`); `ADJ_TIMECONST` adds 4 unless `STA_NANO`, and `maxerror` grows 500 µs a second until `STA_UNSYNC`. Corrections are computed in closed form from the last adjtimex call (`kernel/compatibility/linux/system/time/time.c`), so reading the clock costs no per-tick work and loses no precision. A step clears the NTP state as Linux `ntp_clear` does. The CMOS clock is not written back |
| System | uname, sethostname, setdomainname, sysinfo, getrlimit, setrlimit, prlimit64, getrandom | done; limits are per process and inherited; `NOFILE` and the memory limits ([memory.md](memory.md#limits)), `NPROC`, `SIGPENDING`, `CPU`, `FSIZE` and `NICE` ([process-management.md](process-management.md#resource-limits)) are enforced, `RTPRIO` and `MSGQUEUE` are stored only; `sysinfo` loads are 0 |
| Reboot | reboot (RESTART, RESTART2, HALT, POWER_OFF, CAD_ON/OFF, KEXEC), kexec_load (normal images) | done for `CAP_SYS_BOOT`; RESTART, HALT and POWER_OFF run the orderly shutdown ([drivers/platform.md](../drivers/platform.md#shutdown-and-reboot-kernelcoresystem_powerc-halplatformacpi_powerc)); CAD_ON/OFF are accepted but Ctrl+Alt+Del is not routed to init; `SW_SUSPEND` is `ENOSYS`; no `kexec_file_load` and crash kernels (see [crash-capture.md](crash-capture.md#what-is-left)) |
| OcarinaOs | 400 `shm_create` | private extension for the compositor's shared buffers |

Unknown syscall numbers return `-ENOSYS`.

**User memory and hostile input.** Syscalls touch user memory only through `copy_from_user`, `copy_to_user` and
friends, which return `-EFAULT` for bad pointers, and every return to user mode checks the register state. The
address-space limit is `USER_SPACE_END = 0x7FFFFFFFF000` and `MAP_FIXED` below 64 KiB fails with `EPERM`. See
[kernel-hardening.md](kernel-hardening.md).

## Threads and processes
Process creation, `execve`, exit and wait run without the kernel lock, the address-space copy of a new process included
([scheduler.md](scheduler.md#lock-free-system-calls)); `/proc/<pid>` reads a process under the process lock and holds
it by a reference ([filesystems.md](filesystems.md#locking)). A new process inherits its group, session, limits and
controlling terminal from the calling process; with `CLONE_PARENT` only its parent link goes to the caller's parent,
read in the same hold of the process lock that publishes it.

`clone` with `CLONE_VM` shares the address space. Without it, the child gets a copy (`address_space_clone`): private
pages become **copy-on-write** (both PTEs read-only with the `PTE_COPY_ON_WRITE` software bit and one more page
reference), shared mappings stay shared. The first write fault copies the page, or just makes it writable again when
the faulting space holds the last reference. `CR0.WP` is set, so a syscall writing to user memory takes the same fault.
Private file mappings (ELF segments, shared libraries) map whole file pages read-only and copy-on-write from
`vnode_ops.read_page`: the boot-module page for glibc in `/lib`, the ramfs page, or the page cache for ext4/FAT, so
every process shares one copy until it writes (see [memory.md](memory.md#user-memory-copy-on-write-and-the-page-cache)).
### Futexes
Futex waiters on private memory are keyed by (address space, virtual address), because copy-on-write moves the page;
on shared memory by physical address. A call with `FUTEX_PRIVATE_FLAG` (`FUTEX2_PRIVATE` in `futex_waitv`) is keyed
by (address space, address) at once, with no region lookup, like Linux `get_futex_key`; glibc's mutexes and condition
variables use it. A key hashes (Fibonacci hashing) to one of 256 buckets, each a FIFO list with its
own spinlock; requeue takes both bucket locks in address order. `FUTEX_WAKE_OP` changes the second word with a
`lock cmpxchg` loop on user memory and decodes its argument like Linux: 12-bit operand and comparison argument
sign-extended, an `OPARG_SHIFT` shift above 31 masked to 5 bits, an unknown operation or comparison `-ENOSYS`.
**futex_waitv** (Proton's fsync) takes up to 128 `struct futex_waitv` entries (32-bit words only; `FUTEX2_NUMA` and
`FUTEX2_MPOL` are accepted, there is one node). The waiters are one heap array queued in the same buckets, so a
`FUTEX_WAKE` on any word wakes the thread; it returns the index of a woken word, `EAGAIN` when a word no longer holds
its value, `ETIMEDOUT` at the absolute `CLOCK_MONOTONIC` or `CLOCK_REALTIME` deadline (nanosecond precision) and
`ERESTARTSYS` on a signal, like Linux `futex_wait_multiple`.
**Without the kernel lock.** `futex` and `futex_waitv` run on every CPU at once ([scheduler.md](scheduler.md#lock-free-system-calls)):
- A waiter joins its bucket before it reads the word (Linux `futex_wait_setup` order). A waker changes the word first
  and then takes the bucket lock, so it either finds the waiter or ran before it queued, and then the waiter reads the
  new value and returns `EAGAIN`.
- `FUTEX_CMP_REQUEUE` compares the word under both bucket locks, with interrupts off so a fault fails instead of
  sleeping (Linux `futex_get_value_locked`); a fault there is resolved with the locks dropped and the call runs again.
- A woken waiter's `bucket` pointer is cleared last, after `sched_wake`; `futex_waiter_unqueue` waits on the bucket
  lock while it is set, so the woken thread cannot return and exit while the waker still uses it (Linux `wake_q`).
- A wake or requeue that meets a priority-inheritance waiter returns `-EINVAL`, as on Linux.
- The priority-inheritance commands run under the **PI lock** (one sleeping mutex in `futex_priority_inheritance.c`).
  It guards every `futex_pi_state_t`, the owners' `pi_states` lists, and PI waiters leaving their bucket: a PI waiter
  sleeps without it and takes it again before it unqueues, so a waiter that `UNLOCK_PI` picked stays queued until the
  hand-off. Bucket lists are still read under the bucket spinlock, since plain waiters change them at any time.
- An owner is looked up by TID under the process lock. The exit hand-over (`futex_release_pi_states`) marks the
  thread `pi_states_closed` in the same PI-lock hold, so a locker either attaches before it (and is handed the word)
  or finds the owner gone: then it reads the word again and retries if the robust-list exit changed it, else returns
  `ESRCH` (Linux `handle_exit_race`; glibc asserts on `ESRCH` for a robust mutex, so this order matters).

**Priority-inheritance futexes** (glibc `PTHREAD_PRIO_INHERIT` mutexes, PipeWire). The word holds the owner's TID,
`FUTEX_WAITERS` and `FUTEX_OWNER_DIED`, as on Linux. A contended word gets a `futex_pi_state_t` (Linux
`futex_pi_state`) on its bucket and on its owner's `pi_states` list; PI waiters are queued with bitset 0, so
`FUTEX_WAKE` and `FUTEX_REQUEUE` never touch them. `UNLOCK_PI` writes `FUTEX_WAITERS | new owner` and wakes the longest
waiter, which then owns the lock (Linux orders by priority; all `SCHED_OTHER` threads have the same one, so FIFO is
the same order today). When an owner exits or execs, its states go to their first waiters, and the new owner writes
its own TID into the word, keeping `OWNER_DIED` from the robust list (Linux `exit_pi_state_list`,
`fixup_pi_state_owner`), so a robust PI mutex returns `EOWNERDEAD`. `LOCK_PI` takes an absolute `CLOCK_REALTIME`
timeout, `LOCK_PI2` and `WAIT_REQUEUE_PI` `CLOCK_MONOTONIC` unless `FUTEX_CLOCK_REALTIME` (any other PI call with that
flag is `ENOSYS`); errors are `EDEADLK` (own lock), `EPERM` (unlock by a non-owner), `ESRCH` (owner TID gone),
`EAGAIN` (`TRYLOCK_PI`), and an interrupted lock wait restarts (`ERESTARTNOINTR`). `CMP_REQUEUE_PI` takes the PI word
for the first waiter when it is free and moves the others onto it as PI waiters. Priority boosting waits for real-time
scheduling classes (S2), the only case where Linux boosts. `CLONE_THREAD` puts the thread in the caller's thread group: `getpid`
returns the group leader's pid, and `exit_group` or a fatal signal ends every thread. A new kernel thread starts in
`thread_entry_trampoline` like every other thread. The child's `trap_frame_t` sits just below its kernel stack top, and
`linux_thread_start` returns to user mode through it. The FS base (TLS) and the FXSAVE area are saved and restored per
thread in `switch_to` (`kernel/sched/sched.c`).

`execve` reads the file from the VFS and replaces the address space. It closes `FD_CLOEXEC` descriptors, resets
handled signals to default and wakes a `vfork` parent. At exit and at exec a thread does what Linux's `mm_release` does
(`linux_thread_release_user_memory`): it walks its robust list (at most 2048 entries) and marks every lock word it still
owns with `FUTEX_OWNER_DIED`, waking one waiter; then, if another thread or a `vfork` parent shares the memory, it writes 0
to `clear_child_tid` and futex-wakes it. Both fields are cleared first, and a fault on either write is skipped, so a bad
address cannot crash the kernel or reach the next image. Then the process becomes a zombie, its children are reparented to the closest subreaper ancestor or to init
(PID 1, see [init.md](init.md)), and the parent gets SIGCHLD and is woken in `wait4`.

Lifetime (SMP-safe, see [scheduler.md](scheduler.md#thread-teardown)): a dying thread only marks itself dead and
switches away; the CPU that switched away hands it to the reaper, which frees its kernel stack and `linux_thread_t`.
A `linux_process_t` holds one reference for its zombie (dropped by `wait4`/`waitid` or an ignoring parent) and one per
thread not yet freed; the address space goes with the last freed thread, because only then has no CPU its page map
loaded. A multithreaded `execve` first kills the other threads and waits (killable) until the reaper has freed them; a
second `execve` meanwhile, or a pending fatal signal, gives `-EAGAIN` (Linux `de_thread`). `clone` fails with `-EINTR`
once the caller is being killed, and a `vfork` parent's wait is killable.

## Descriptor table
`fd_table_t` grows like Linux `fdtable`: one block holds the slots, the open bitmap, the `FD_CLOEXEC` bitmap and a
second-level bitmap of full words (Linux `full_fds_bits`). A new table has 64 slots (536 bytes); `fd_install` finds
the lowest free descriptor by skipping full words 64 at a time and doubles the block when the descriptor is past its end.
`fork` copies only up to the highest open descriptor, so a table that once grew shrinks again in the child.
Descriptors must stay below the `RLIMIT_NOFILE` soft limit: `open`/`dup`/`eventfd` give `EMFILE`, `dup2`/`dup3` give
`EBADF`, `F_DUPFD` gives `EINVAL`; `poll` refuses more entries than the limit (`EINVAL`) and `select` is clamped to the
table size, as on Linux. The defaults are 1024 (soft, safe for `select`) and 524288 (hard, systemd's default, which
Proton's esync checks for); the hard limit can go up to `nr_open` = 1048576 (`EPERM` above it, and raising it needs
uid 0). Test: `OCARINA-ABI-FD-LIMIT-OK` (100,000 eventfds, a high `dup2`, `fork` of the grown table).
A spinlock per table guards every slot and bitmap change, so `close`, `dup`, `dup2` and `dup3` run without the kernel
lock and lookups take a reference under it; growing the table swaps the block under the kernel lock as well
([scheduler.md](scheduler.md#files-without-the-kernel-lock)).

`readv` and `writev` make one read or write per iovec, except on files with `file_operations_t.whole_vectors`
(Linux driver character devices such as `/dev/vhci`), which get all iovecs in one call, as Linux `write_iter` drivers
do: BlueZ writes one HCI packet as a type byte plus its payload ([bluetooth.md](../drivers/bluetooth.md#character-devices)).

## ntsync
`/dev/ntsync` implements the Linux 6.14 UAPI (`include/uapi/linux/ntsync.h`) that Wine 10 and Proton use for NT
semaphores, mutexes and events. Every `open` makes a device; `NTSYNC_IOC_CREATE_SEM`/`MUTEX`/`EVENT` return an
`O_CLOEXEC` descriptor for a new object, which keeps its device alive. The object ioctls (`SEM_RELEASE`,
`MUTEX_UNLOCK`, `MUTEX_KILL`, `EVENT_SET`/`RESET`/`PULSE`, the three `*_READ`) return the previous state and the Linux
errors (`EINVAL`, `EOVERFLOW`, `EPERM`; a killed mutex reads and is acquired with `EOWNERDEAD`, Windows
`WAIT_ABANDONED`). `NTSYNC_IOC_WAIT_ANY` and `WAIT_ALL` take up to 64 objects of the same device, an absolute
`CLOCK_MONOTONIC` timeout (`NTSYNC_WAIT_REALTIME` for `CLOCK_REALTIME`, `UINT64_MAX` for none), an owner for
mutexes and an optional alert event whose index is `count`. Each object keeps a FIFO list of wait-any entries and one
of wait-all entries; a state change first tries the wait-all waiters (all objects at once, or nothing), then hands
the object to wait-any waiters in order, like Linux `try_wake_all_obj` and `try_wake_any_obj`. The big kernel lock
replaces Linux's per-object and `wait_all_lock` locks. A wait-all names each object once (`EINVAL`, checked with a
per-wait marker instead of a scan), a satisfied wait reports success even if a signal or the deadline came at the
same time, and a signal otherwise gives `ERESTARTSYS`. Test: `OCARINA-ABI-NTSYNC-OK` (the cases of the Linux
selftest `tools/testing/selftests/drivers/ntsync`: object states, wait-any and wait-all, wake-ups from other
threads, alerts, closing objects during a wait).

## cgroup v2
The unified hierarchy (Linux `Documentation/admin-guide/cgroup-v2.rst`) is mounted at `/sys/fs/cgroup`, and
`/proc/self/cgroup` reads `0::/path`, as on a cgroup2-only Linux. The interface follows what systemd needs (the list
in the illumos-joyent cgroup2 emulation for systemd) and what runtimes read (`cpu.max`, `cpu.weight`, `pids.max`).
The core runs under its own cgroup lock, not the kernel lock (scheduler.md, ["Cgroup lock"](scheduler.md#cgroup-lock)).
- **Tree:** a `cgroup_t` per directory. Children are found by name in an AVL tree and listed in readdir order from an
  `id_table` (the readdir cursor is the child id, so a listing survives a concurrent `mkdir` or `rmdir`). Interface files
  get a vnode on lookup that holds a cgroup reference. A cgroup lives while it is linked, has children, processes, or
  open files; after `rmdir` it counts as a dying descendant until then.
- **Core files:** `cgroup.procs` (write a pid, a thread id of the group, or 0 for the writer: the whole process moves),
  `cgroup.threads` (moving a single thread to another cgroup is `EOPNOTSUPP`: there are no threaded cgroups),
  `cgroup.controllers`, `cgroup.subtree_control` (`+name`/`-name`; an unknown name is `EINVAL`, a controller the parent
  does not offer `ENOENT`, enabling it in a non-root cgroup with processes or disabling it while a child still enables
  it `EBUSY`), `cgroup.events` (`populated` and `frozen`), `cgroup.freeze`, `cgroup.type` (`domain`; `threaded` is `EOPNOTSUPP`),
  `cgroup.max.descendants`, `cgroup.max.depth` (`mkdir` gives `EAGAIN` past them), `cgroup.stat`, `cgroup.kill`
  (`1` sends `SIGKILL` to the subtree, other numbers are `ERANGE`), `cpu.stat`, and the pressure files `io.pressure`,
  `memory.pressure` and `cpu.pressure` (Linux PSI format: `some`/`full` lines with `avg10`, `avg60`, `avg300` and
  `total` in microseconds, from the scheduler's per-group pressure accounting, [scheduler.md](scheduler.md#pressure-psi-kernelschedpressure_groupc);
  read-only, PSI triggers are CGROUP-3). The root has no `cgroup.type`,
  `cgroup.events`, `cgroup.freeze`, `cgroup.kill` or controller files except `io.stat`. Writing a read-only file, or reading
  `cgroup.kill`, fails the `open` with `EACCES` (kernfs).
- **Change notification:** `cgroup.events` keeps a change counter per cgroup and each open file remembers the counter it
  last read from offset 0. `poll` returns `POLLPRI | POLLERR` once the counter moved, and the change wakes the
  pollers through a wait queue (`linux_wait_queue_wake_deferred`, so it works under spinlocks). `populated` changes where
  the count of live processes below leaves or reaches zero, `frozen` as below. `memory.events` notifies the same way.
  The change also raises `IN_MODIFY` on the file's vnode and on its directory ([inotify](#inotify)), which is what systemd
  watches; every notifying file keeps one live vnode per cgroup so a watch survives the file being opened again, and
  `rmdir` of the cgroup gives the watchers `IN_DELETE_SELF` and `IN_IGNORED`.
- **Freezing:** `cgroup.freeze` (`0`/`1`, `ERANGE` otherwise) freezes the cgroup and everything below it, also cgroups
  made later. Every return to user mode parks the thread of a frozen cgroup on a wait queue (`cgroup_freeze_park`, from
  the same return path that delivers signals); sleeping threads are woken and running ones interrupted, so each reaches
  its park. A blocking call that ends early this way returns like a signal interrupted it: `ERESTARTSYS` calls restart
  after the thaw, the others return `EINTR`. `frozen 1` in `cgroup.events` appears once every live thread below is
  parked (a zombie's thread never parks and is not counted); `cgroup.kill` still kills a frozen group.
- **Delegation:** the owner of a cgroup directory (the creator's fsuid and fsgid, changed with `chown`) also owns
  `cgroup.procs`, `cgroup.threads` and `cgroup.subtree_control`; every other file stays root's. `chown` and `chmod` of
  a cgroup directory work, on those three files only a change to what they already have succeeds (the ownership
  follows the directory, so no file can drift from it), anything else is `EPERM`. Moving a process
  (`cgroup.procs`, `CLONE_INTO_CGROUP`) needs, as in Linux `cgroup_procs_write_permission`, root or the process's
  own uid, and write permission on the directory of the common ancestor of source and destination (`EACCES`); the
  credentials are the SEC-8 ones of the calling thread.
- **rename:** a cgroup can be renamed within its parent (`EEXIST` for a taken or interface-file name, `EIO` for
  another parent, `ENOTDIR` for an interface file, `EPERM` for the root), like kernfs.
- **Cgroup namespaces:** `unshare(CLONE_NEWCGROUP)` (`CAP_SYS_ADMIN`, other `unshare` flags are `EINVAL`) makes the
  caller's cgroup the namespace root; children inherit it. `/proc/self/cgroup` shows paths relative to it, with `/..` for
  cgroups above it. There is no mount namespace, so `/sys/fs/cgroup` keeps showing the whole tree.
- **Membership:** a process is on its cgroup's list from creation until it becomes a zombie; `rmdir` fails with
  `EBUSY` while live processes or child cgroups remain. A new process starts in the caller's cgroup, or, with clone3
  `CLONE_INTO_CGROUP` (88-byte `clone_args`), in the cgroup whose directory descriptor it names (`EBADF` for any other
  descriptor, `EBUSY` for a cgroup that enables controllers below it, `EOPNOTSUPP` with `CLONE_THREAD` into another
  cgroup). Migration moves the process's threads to the new CPU group at once.
- **Controllers** (`cgroup_controller_t`: name, files, `enable`, `disable`, `can_fork`) appear in a child once the
  parent's `cgroup.subtree_control` enables them. A memory controller plugs in as one more table entry with its own
  state in `cgroup_t` (MEM tickets).
  - **cpu:** `cpu.weight` (1..10000, `ERANGE` outside), `cpu.weight.nice` and `cpu.max` (`$MAX $PERIOD` in
    microseconds, period 1 ms..1 s, quota at least 1 ms) feed the scheduler's CPU groups, which compete as one entity
    per CPU like Linux group scheduling ([scheduler.md](scheduler.md#cpu-groups)).
    `cpu.stat` reports `usage_usec` for every cgroup (user and system time are not told apart: all of it is
    `user_usec`) and, with the controller, `nr_periods`, `nr_throttled` and `throttled_usec`.
  - **pids:** every thread is charged to its process's cgroup and all ancestors (`pids.current`, `pids.peak`); `fork`
    and `clone` fail with `EAGAIN` where `pids.max` is reached, counted in `pids.events`. A thread stops counting when
    it exits; a process's last thread counts until the zombie is reaped, as in Linux.
  - **cpuset:** `cpuset.cpus` (`0-1,3`; empty = the parent's CPUs; `EINVAL` for an offline CPU or a bad list),
    `cpuset.cpus.effective` (also in the root), `cpuset.mems` (empty or node 0, `EINVAL` otherwise),
    `cpuset.mems.effective` (`0`), and `cpuset.cpus.partition`: `member`, `root` or `isolated`, shown as
    `root invalid (reason)` when it no longer holds. A partition needs a parent that is the root or a valid partition, its
    own CPUs among the parent's, no overlap with its siblings, and a CPU left for the parent's own processes; the write is
    `EINVAL` otherwise. The scheduler runs a thread only where `cpuset.cpus.effective` and its `sched_setaffinity` mask agree
    ([scheduler.md](scheduler.md#cpu-choice-and-load-balancing)).
  - **memory:** `memory.current`, `memory.peak`, `memory.min`, `memory.low`, `memory.high`, `memory.max`, `memory.reclaim`,
    `memory.events` (`low high max oom oom_kill`), `memory.stat` (`anon`, `file`), `memory.oom.group`, `memory.swap.current`,
    `memory.swap.max`, `memory.swap.events`, in bytes (`K`, `M`, `G` suffixes, `max`, rounded down to pages). How pages are
    charged, reclaimed, throttled and killed is in [memory.md](memory.md#memory-cgroups).
  - **io:** `io.stat` counts, per whole disk (`MAJOR:MINOR`), the bytes and operations that reached the block layer
    (`rbytes`, `wbytes`, `rios`, `wios`; `dbytes` and `dios` stay 0) for the cgroup and everything below it. The block
    layer reports each completed transfer to a hook; the I/O is charged to the cgroup of the calling process, and to the
    root for kernel threads (page-cache write-back is not attributed to the writer). `io.weight` (`default N`, a bare
    `N`, or `MAJOR:MINOR N`, 1..10000) and `io.max` (`MAJOR:MINOR rbps= wbps= riops= wiops=`, `max` or a number) accept
    and show only values for existing disks (`ENODEV` otherwise). Both are enforced: before each transfer the block
    layer asks the controller for a slot (`io.max`) and then for the disk (`io.weight`). Every limit (`rbps`, `wbps`, `riops`, `wiops`) of the caller's cgroup and each
    ancestor admits a request every cost/rate seconds on a virtual-time schedule (the first request goes at once), and
    the caller sleeps in `sched_block_current` until the latest slot, so nothing spins.
    `io.weight` is proportional sharing by start-time fair queueing, one queue per disk: a request gets a start tag
    from its cgroup's virtual finish time and a cost of its bytes plus 4096 (the seek and command overhead) divided by the
    cgroup's *hierarchical weight share* (its weight over the sum of the weights of the active siblings, multiplied down the
    tree, like Linux iocost's `hweight`); the request with the lowest start tag is dispatched next, requests wait in an
    AVL tree and sleep until admitted, and the finishing request admits the next. A cgroup is active while it has queued or
    running requests, and for 8 ms after its last one finished (16 such lingering flows per disk; like iocost, a reader between two
    requests still counts in its parent's sum, and a weight change updates the sum at once). After every request the disk idles for up
    to 8 ms for the cgroup just served (BFQ's `slice_idle`, a timer, no polling): another cgroup's request waits only if its start
    tag is not below the start tag the served cgroup's next request will get, ties going to the served one, so a synchronous reader keeps its share. Block transfers on disks that cannot overlap requests (the ATA PIO
    path holds the CPU for the whole transfer) gain nothing from queueing; only a disk whose requests really overlap (virtio-blk,
    NVMe, AHCI) shows the ratios. **Locking:** the hooks run without the kernel lock. One sleeping lock (`io_lock`) covers
    every cgroup's io entries, every disk's fair queue and the load of `process->cgroup`; it is dropped before any sleep for
    a slot or the disk. A weighted request counts in its cgroup's `io.requests` instead of taking a cgroup reference, and a
    freed cgroup (`cgroup_io_release`) waits until that count is 0; a later request cannot name it, because it loads
    `process->cgroup` under `io_lock` and the migration away happened before the cgroup's last reference went.
- **Namespace creation:** `clone` and `unshare` with `CLONE_NEWCGROUP` (`CAP_SYS_ADMIN`, else `EPERM`); `unshare` with
  any other flag, and `clone` with any other namespace flag, is `EINVAL` as on a Linux built without those namespaces.
- **Gaps:** `setns` for cgroup namespaces and `/proc/<pid>/ns/cgroup` (nsfs exposes UTS and IPC), the mount view of a cgroup namespace
  (needs the SEC-12 mount namespaces), PSI triggers on the pressure files (CGROUP-3), threaded cgroups, `io.cost`,
  `io.latency`, `memory.stat` beyond `anon` and `file`, a per-cgroup page-cache LRU (backlog CGROUP-2).
Test: `OCARINA-ABI-CGROUP-OK` (hierarchy and errors, `cpu.weight`/`cpu.max` with a throttled child, a group with one
spinner and a group with eight sharing CPU 0 about 1:1 by `cpu.stat`, `pids.max` refusing a
fork, `cgroup.kill`, `CLONE_INTO_CGROUP`, `statfs` and `mountinfo`, `POLLPRI` on `cgroup.events` for `populated` and
`frozen`, a counting child that stops and resumes under `cgroup.freeze` and is still killed while frozen, the io files
and the root `io.stat` after the mount probe, a uid 1000 delegatee that makes and joins a child cgroup and is refused
everywhere else, `rename`, `unshare` and `clone` with `CLONE_NEWCGROUP`, `io.max riops=2` stretching four disk reads to over 1.4 s (when a disk is present), and the sequence systemd runs for a service: mount check,
controllers, unit cgroup with limits, join, events, leave, remove); the leak test makes and removes a cgroup every
iteration.
Further markers: `OCARINA-ABI-CGROUP-IO-THROTTLE-OK` and `-IO-WEIGHT-OK` read 512-byte sectors from a virtio-blk disk
(`/dev/vda`, 16 MiB) for 1.5 s and compare the bytes read: unlimited, with `io.max rbps=20480` (within half to 1.5 times
what the limit allows, and at least three times less than unlimited), after removing it; and two readers in cgroups of
`io.weight` 100 and 100 (1:1, within 2:3 to 3:2), 100 and 300 (heavy gets between 2 and 4.5 times the light one), and equal
again (they `SKIP` when the disk is missing); `-MEMORY-OK`, `-MEMORY-MAXIMUM-OK`, `-MEMORY-HIGH-OK`,
`-MEMORY-PROTECTION-OK` (`memory.min` and `memory.low`), `-MEMORY-OOM-GROUP-OK`, `-MEMORY-REMOVE-OK`;
`-CPUSET-OK`, `-CPUSET-PLACEMENT-OK` and `-CPUSET-PARTITION-OK` (need two CPUs, `SKIP` with one), `-CPUSET-REMOVE-OK`.

## inotify
`inotify_init1` (`IN_NONBLOCK`, `IN_CLOEXEC`), `inotify_add_watch` and `inotify_rm_watch` (`kernel/compatibility/linux/file/inotify/inotify.c`) on top of the
VFS watch layer ([filesystems.md](filesystems.md#change-notification-kernelvfsnotifyc)). Reads return Linux
`struct inotify_event` records (`wd`, `mask`, `cookie`, `len`, NUL-padded name to 4 bytes) and `EINVAL` for a buffer smaller
than one; an identical event at the end of the queue is merged; the queue overflows at 16384 events with one
`IN_Q_OVERFLOW` (`wd` -1); `FIONREAD` reports the bytes ready; `poll`/`select`/`epoll` report `POLLIN`. Watches take
`IN_ONLYDIR`, `IN_DONT_FOLLOW`, `IN_MASK_ADD`, `IN_MASK_CREATE` (`EEXIST`) and `IN_ONESHOT`; descriptors count up and wrap
(adding a vnode the same instance already watches changes the mask and returns the same descriptor); `IN_IGNORED` follows
`inotify_rm_watch`, `IN_ONESHOT` and a deleted object. Limits: 8192 watches per instance (`ENOSPC`), 1024 instances
(`EMFILE`). Watches are kept in an AVL tree by descriptor. No fanotify. The watches and the queue live under the VFS
lock, the instance count is atomic, and the calls and the instance file run without the kernel lock (the calls hold the
instance's file by a reference, so a `close` in another thread cannot free it under them).
Test: `OCARINA-ABI-INOTIFY-OK` (argument errors, directory and file events with names and rename cookies, the flags,
`FIONREAD`, overflow, on `/tmp` (ramfs), `/mnt/sda` (ext4) and `/mnt/sdb` (FAT)) and `OCARINA-ABI-CGROUP-INOTIFY-OK`.

## statfs and mounts
`statfs` and `fstatfs` (`filesystem_information.c`) report the filesystem of the mount a vnode belongs to: `f_type` is the
mount's magic (`vfs_mount_describe` names a mount: ext4 `0xEF53`, exFAT, NTFS, vfat, cgroup2 `0x63677270`, ramfs
`0x858458f6` by default; a descriptor without a vnode such as a pipe reports the anonymous-inode magic), `f_namelen` is
255 and `f_flags` carries `ST_NOSUID | ST_NODEV | ST_NOEXEC` for cgroup2. The filesystems keep no free-space counters,
so `f_blocks`, `f_bfree`, `f_bavail`, `f_files` and `f_ffree` are 0 (`df` shows 0 sizes). `/proc/<pid>/mountinfo` (including `/proc/self/mountinfo`) and
`/proc/mounts` list the mount table in Linux format (`22 22 0:N / /sys/fs/cgroup rw,nosuid,nodev,noexec,relatime - cgroup2
cgroup2 rw`); the source of a disk mount is `none`, as the mount table does not remember the device yet.

## Signals
Each process has 64 `sigaction` slots. Each thread has a mask and a pending set (the process has a shared pending set
too). A standard signal sent twice before delivery is delivered once; every real-time signal (`SIGRTMIN` and up) is
queued with its `siginfo` and `si_value` (`rt_sigqueueinfo`, `rt_tgsigqueueinfo`), at most `RLIMIT_SIGPENDING` per real
user ([process-management.md](process-management.md#resource-limits)); past that a `kill` still sets the bit without
data and a `sigqueue` gets `-EAGAIN`. Stop, continue and terminal signals are in [process-management.md](process-management.md#signals-and-job-control-signalc). Fault signals are dequeued first, then the
lowest number. A signal is dropped as ignored only if the target does not block it (the leader thread's mask for a
process signal); `sigtimedwait` keeps the old mask in `real_blocked`, so a blocked default-ignored SIGCHLD still reaches
it. A fault signal raised while blocked or ignored resets the handler to `SIG_DFL` and kills (Linux `force_sig`).
Timespecs saturate at `KTIME_MAX`, so `sleep infinity` sleeps. Signals go out on the way back to user mode, after a syscall or an exception. The kernel
builds an `rt_sigframe` (return address = `sa_restorer`, `siginfo_t`, `ucontext_t` with the FXSAVE state) on the user
stack or the alternate stack. A blocked syscall returns `-EINTR`. It is restarted when the handler has `SA_RESTART` and
the call returned `-ERESTARTSYS` on the syscall path (`frame->vector` holds the syscall number, Linux `orig_ax`;
`rt_sigreturn` sets it to -1, so a restored `-ERESTARTSYS` is never restarted). CPU faults in user mode become SIGSEGV (`SEGV_MAPERR`/`SEGV_ACCERR`), SIGBUS, SIGFPE,
SIGILL or SIGTRAP through `idt_set_exception_hook`.
Signal state is guarded by the process lock, so every signal call runs without the kernel lock ([scheduler.md](scheduler.md#process-lock)).

## vDSO
Every Linux process gets `linux-vdso.so.1` (`kernel/compatibility/linux/vdso/`), like Linux: glibc and musl find it
through `AT_SYSINFO_EHDR` and call `clock_gettime`, `gettimeofday`, `time` and `getcpu` there, without entering the
kernel. Games read the clock many times per frame (Wine's `QueryPerformanceCounter` is `clock_gettime`).
- **Image:** `vdso_functions.c` is built with its own flags (`-fPIC -shared`, no stack protector) and `vdso.lds`
  (after Linux `vdso-layout.lds.S`) into a one-page shared object with `DT_HASH`, `DT_GNU_HASH` and the `LINUX_2.6`
  symbol version, without relocations; `vdso_image.asm` includes it into the kernel image (`incbin`).
- **Mapping:** `vdso_initialize` copies it into its own pages after a clock page (Linux vvar). `exec` maps both as one
  read-only device region, then makes the image executable, so `/proc/<pid>/maps` shows `[vvar]` and `[vdso]`; fork
  shares the pages, `mprotect` cannot add write access.
- **Clock page** (`vdso_data.h`): a sequence count (odd while the kernel writes, Linux `vdso_write_begin`), the TSC
  line of the monotonic clock (`system_timer_tsc_parameters`) and `CLOCK_REALTIME` as a line: the offset and NTP rate
  `system/time.c` publishes under `clock_lock` after every `settimeofday`, `clock_settime` and `adjtimex`.
  `CLOCK_BOOTTIME` adds the page's boot-time offset (time spent in S3). After a resume `linux_time_resume`
  republishes the TSC line, the boot-time offset and the realtime line ([drivers/sleep.md](../drivers/sleep.md)).
- **Fallbacks:** with the HPET as clock source (no invariant TSC and no `tsc=reliable`), while an NTP phase or
  `adjtime` slew runs (realtime is then no line), for the CPU-time clocks and for an unknown clock the vDSO makes the
  system call, which is lock-free too.
- **getcpu:** each CPU writes its number into `IA32_TSC_AUX` (`cpu_processor_number_initialize`, Linux
  `setup_getcpu`), which `RDTSCP` returns; without RDTSCP the vDSO makes the system call.

## Memory
`address_space_t` keeps its regions (start, end, protection, flags, backing vnode and offset) in a range tree with the
largest free gap per subtree: lookup and free-range search are O(log n), compatible neighbours merge, and range
operations walk only present page tables and flush the TLB once per batch ([memory.md](memory.md#user-address-spaces-region-tree-and-range-operations)). Pages are
mapped on first touch by `address_space_handle_fault`. File mappings read from the vnode on fault. `MAP_SHARED` file
mappings of mappable vnodes (memfd, `/dev/shm`, `/dev/fb0`) map the backing pages themselves, so writes show up in the
file. `MAP_SHARED` mappings of ext4, FAT and exFAT files map page cache pages; `munmap`, exit and `msync` pass the
CPU's dirty bits to the page cache, and `msync(MS_SYNC)`, `fsync` and `sync` write those pages to the disk
([filesystems.md](filesystems.md#durability-and-corrupt-disks)). A region holds a vnode reference, so a mapped file
stays alive after `close` and `unlink`. `brk` grows a dedicated heap region. A shared mapping of a file opened
without write access cannot become writable (`mprotect` returns `EACCES`, Linux `VM_MAYWRITE`), and kernel writes into
user memory (`CLONE_CHILD_SETTID`, the `execve` stack) obey `PROT_WRITE`.

**Layout and ASLR (SEC-6).** Every `execve` picks a new layout (`address_space_choose_layout`) with the same entropy
as Linux x86-64:

| Region | Fixed layout (`ADDR_NO_RANDOMIZE`) | Random part |
|--------|------------------------------------|-------------|
| PIE executable | `0x555555554000` (Linux `ELF_ET_DYN_BASE`) | + 28 bits of pages (up to 1 TiB), Linux `arch_mmap_rnd` |
| mmap area (top-down) | below `0x7F0000000000` | − 28 bits of pages |
| dynamic loader (`PT_INTERP`) | at the mmap top, just above the mmap area | moves with the mmap top |
| initial stack | ends at `0x7FFFFFFFF000` | − 22 bits of pages (up to 16 GiB, `STACK_RND_MASK`), then a 16-byte-aligned gap below 8 KiB (`arch_align_stack`) |
| brk heap | right after the image | + 18 bits of pages (up to 1 GiB, Linux 6.9+ `arch_randomize_brk`) |

Non-PIE (`ET_EXEC`) images stay at their link address. The bits come from the kernel random generator
([kernel-hardening.md](kernel-hardening.md#random-numbers-sec-5)). `personality(2)` (syscall 135) stores the value per process,
inherited by `fork` and kept across `execve`; only `ADDR_NO_RANDOMIZE` has an effect (Wine's preloader and
`setarch -R` use it). The base is page-aligned only: segments with `p_align` above 4 KiB are not aligned further.

## Blocking
`wait.c` is the one block/wake primitive of the personality. It sits on two scheduler calls:
`sched_block_current(deadline)` blocks the current thread until `sched_wake(thread)` or until the deadline in
nanoseconds (the thread's own timer event on a one-shot per-CPU timer queue, see [scheduler.md](scheduler.md)).
`linux_sleep_until(nanoseconds)` sleeps to an exact deadline; `linux_sleep(tick)` and the poll, futex and timerfd
timeouts still count in 10 ms ticks.

- `linux_wait_queue_t` is a doubly linked list of `linux_wait_entry_t` (add and remove are O(1)). An entry either
  wakes its thread or runs a callback (`wake`), and exclusive entries sit at the tail: `linux_wait_queue_wake(queue,
  events)` runs every non-exclusive entry and stops at the first exclusive one that woke (Linux wake-one). A thread
  sleeping on one queue uses the entry embedded in `linux_thread_t`; `linux_wait_queue_sleep` returns `WAIT_WOKEN`,
  `WAIT_INTERRUPTED` (a signal is pending) or `WAIT_TIMED_OUT`. Futexes, `wait4` and vfork use their own queues.
  Each queue has a spinlock, and wake callbacks run under it ([scheduler.md](scheduler.md#files-without-the-kernel-lock)).
- **Per-object queues.** Every pollable object owns its queues and wakes them with the events that changed: pipes
  (readers and writers), AF_UNIX endpoints, AF_INET sockets (woken by a TCP notify hook in the network thread),
  eventfd, timerfd (a kernel timer event), epoll instances, evdev devices, DRM clients, ALSA PCM streams and the ALSA
  timer. A write to one pipe wakes only that pipe's readers. Interrupt handlers and timer callbacks cannot take the
  kernel lock, so they call `linux_wait_queue_wake_deferred`: the queue goes on a spinlock-protected list that the
  services thread drains (`KERNEL_SERVICE_IO_NOTIFY`); an object whose queue may be on that list calls
  `linux_wait_queue_destroy` before it is freed.
- **Poll tables** (Linux `poll_table`). `poll(file, table)` reports the ready mask and calls `poll_wait(table, queue)`
  for every queue it depends on. `poll`, `select` and blocking I/O use a `poll_set_t`: the first pass adds an entry
  (holding a file reference) on each registered queue, later passes only re-check, and the thread sleeps until an
  entry wakes it, a signal or the deadline. `file_wait_ready(file, events)` turns this into blocking read/write with
  `O_NONBLOCK` (`-EAGAIN`) and signal (`-ERESTARTSYS`) handling. io_uring sets `call_nonblocking` on the calling
  thread for one operation (`file_nonblocking` then reports 1), so it never changes the shared open file another
  thread may be blocked on.
- **epoll** (`poll_syscalls.c`, Linux `eventpoll.c`). Interests live in an AVL tree keyed by (file, fd), so
  `epoll_ctl` is O(log n), and on a list in the watched file, so its last release drops them. Adding an interest
  polls the file with a table that hooks a callback entry onto each of its queues. The callback puts the interest on
  the instance's ready list in O(1) and wakes the instance's waiters, so `epoll_wait` visits only the ready list:
  O(ready), not O(watched). Each ready interest is polled again before it is reported; level-triggered ones go back
  to the tail, edge-triggered ones wait for the next callback, `EPOLLONESHOT` ones are disabled until
  `EPOLL_CTL_MOD`, and `EPOLLEXCLUSIVE` hooks are exclusive entries (only allowed with `EPOLL_CTL_ADD`, not on epoll
  files, `EINVAL` for `MOD`). An epoll file is readable when an interest on its ready list is ready; nesting is
  limited to 4 levels and loops give `ELOOP`. Locking (Linux `ep->mtx` and `ep->lock`): a sleeping mutex per instance
  serializes `epoll_ctl`, scans and polls of the epoll file; a spinlock guards the ready list and the flags the
  callback reads. A watched file's last release takes the mutex of each instance that watches it, holding a reference
  on the instance so it outlives the wait, and looks the interest up again once the mutex is held. `epoll_ctl` runs
  without the kernel lock: it holds the target file by a reference, a spinlock guards every file's list of interests
  (instances that watch one file share no mutex), and a file that is not `lock_free` is polled under the kernel lock.
  Adding an epoll file takes the nesting lock (Linux `epnested_mutex`) and checks for loops before it takes the
  instance's mutex; the check takes the mutexes of the nested instances parent first, the order of nested polls.
- **Pipes** keep their 16 KiB ring under a sleeping mutex; `poll` reads the count without it. A write of at most
  `PIPE_BUF` (4096) bytes goes in whole or waits for room, so it never interleaves with another writer's. The two ends'
  last releases may run at once without the kernel lock; an atomic count of open ends lets only the second free the pipe.

**Unifying with platform wait queues.** The platform `wait_queue_t` (`kernel/sched/sched.h`, see
[drivers/platform.md](../drivers/platform.md)) checks a condition under its own spinlock and cannot time out or be
interrupted. When it gains a deadline and a "signal pending" check, `linux_wait_queue_t` can become a thin wrapper:
`linux_wait_queue_sleep` would call `wait_queue_wait` with a condition that reads `entry->woken` or the pending signal
mask.

## io_uring
Code (Linux `io_uring/`): `io_uring.c` (rings, completions, task work, the three syscalls), `io_uring_submit.c` (submission,
links, drain, completion, cancel), `io_uring_operations.c` (the operations), `io_uring_resources.c` (fixed files and
buffers, provided buffers, eventfd, probe, `io_uring_register`). `io_uring_uapi.h` holds the UAPI structures and flags
of Linux 6.18 `io_uring.h`; the private structures are in `io_uring_private.h`.
- **Rings.** `io_uring_setup` rounds the SQ size up to a power of two (at most 32768, `IORING_SETUP_CLAMP` clamps), the
  CQ is twice that unless `IORING_SETUP_CQSIZE`. The SQ and CQ rings share one block of physically contiguous pages
  (`IORING_FEAT_SINGLE_MMAP`: `IORING_OFF_SQ_RING` and `IORING_OFF_CQ_RING` map the same memory, laid out like Linux
  `struct io_rings`, the SQ index array after the CQEs); the SQE array is a second block at `IORING_OFF_SQES`. Both
  sit behind one vnode whose `mmap_redirect` and `page` hooks serve the mappings, so the memory lives until the ring
  file and the last mapping are gone. `IORING_SETUP_NO_SQARRAY`, `SUBMIT_ALL`, `COOP_TASKRUN`, `TASKRUN_FLAG`,
  `SINGLE_ISSUER` and `DEFER_TASKRUN` are accepted; SQPOLL, IOPOLL and the other flags give `EINVAL`, so the kernel never
  polls a ring. Features: `SINGLE_MMAP`, `NODROP`, `SUBMIT_STABLE`, `RW_CUR_POS`, `FAST_POLL`, `POLL_32BITS`, `EXT_ARG`,
  `RSRC_TAGS`, `CQE_SKIP`, `LINKED_FILE`.
- **Submission.** `io_uring_enter` copies each SQE once. Field checks follow the Linux `*_prep` functions; a bad SQE
  posts its error CQE and ends the batch unless `IORING_SETUP_SUBMIT_ALL`, a bad descriptor fails only its request.
  Operations call the file and socket code the syscalls use (`open_file_read_user`, `open_file_vector_transfer`,
  `socket_accept`, `socket_send`, ...), so a fixed file needs no descriptor. An offset of -1 or a pipe or socket uses
  the file position (`IORING_FEAT_RW_CUR_POS`), send adds `MSG_NOSIGNAL`. The file is looked up when the request starts,
  not at submission (`IORING_FEAT_LINKED_FILE`), and the request holds a reference on it.
- **Links and drain.** `IOSQE_IO_LINK` chains start one after the other; the first error, short read or write, or
  `-ETIME` breaks the rest, which complete with `-ECANCELED`. `IOSQE_IO_HARDLINK` continues after a failure. An
  `IORING_OP_LINK_TIMEOUT` after a linked request arms a timer when that request starts waiting: at the deadline the
  request completes with `-ECANCELED` and the timeout with `-ETIME`; if the request finished first the timeout
  completes with `-ECANCELED`. `IOSQE_IO_DRAIN` holds a request back until everything submitted before it finished.
  `IOSQE_CQE_SKIP_SUCCESS` hides successes. A request that fails to prepare fails its chain as Linux `io_submit_fail_init`.
- **Waiting without polling** (Linux fast poll). An operation whose file is ready runs once with `call_nonblocking`.
  When it would block (`-EAGAIN`, or a connect in progress) the request hooks an entry onto every wait queue the file's
  `poll` registers, like epoll. The hook's wake-up puts the request on its process's ready list in O(1), sets
  `IORING_SQ_TASKRUN` and wakes `io_uring_enter` sleepers; the request runs again as task work: in the next
  `io_uring_enter` of the process or on its next return to user mode (`io_uring_task_run`). A file that registers no
  queue (a regular file, a device without `poll`) runs the operation blocking. `RWF_NOWAIT` and `MSG_DONTWAIT` complete
  with `-EAGAIN` instead of waiting.
- **Operations.** NOP, READV, WRITEV, READ, WRITE, READ_FIXED, WRITE_FIXED, FSYNC, POLL_ADD, POLL_REMOVE, TIMEOUT,
  LINK_TIMEOUT, ACCEPT, CONNECT, SEND, RECV, CLOSE, ASYNC_CANCEL, PROVIDE_BUFFERS, REMOVE_BUFFERS.
  `IORING_REGISTER_PROBE` lists them (`last_op` is `REMOVE_BUFFERS`).
- **Multishot.** `IORING_ACCEPT_MULTISHOT`, `IORING_POLL_ADD_MULTI` and `IORING_RECV_MULTISHOT` (with
  `IOSQE_BUFFER_SELECT`, `len` 0) post a CQE per event with `IORING_CQE_F_MORE` and stay armed; a multishot request
  yields after 32 successes in a row and goes on at its next turn. An error, or end of file for recv, ends it with a CQE
  without `F_MORE`. `IOSQE_CQE_SKIP_SUCCESS` with multishot is `EINVAL`. `POLL_REMOVE` updates events and `user_data`
  (`IORING_POLL_UPDATE_EVENTS`, `IORING_POLL_UPDATE_USER_DATA`).
- **Poll and timeouts.** `POLL_ADD` completes with the ready mask. Armed requests sit in an AVL tree by `user_data`, so
  `POLL_REMOVE` and cancel by `user_data` are O(log n). `TIMEOUT` arms a kernel timer whose interrupt-context expiry goes
  through `linux_wait_queue_wake_deferred` to the request's hook and completes with `-ETIME` (`IORING_TIMEOUT_ETIME_SUCCESS`
  keeps a link alive); with `off` > 0 it completes with 0 once that many other CQEs were posted (an AVL tree by target,
  so each CQE checks only the smallest). Timeouts round to the 10 ms tick.
- **Cancel.** `IORING_OP_ASYNC_CANCEL` by `user_data` (default), `IORING_ASYNC_CANCEL_FD` (with `FD_FIXED`), `OP`, `ANY`
  and `ALL`: the canceled request completes with `-ECANCELED`, the cancel with 0 (the number canceled with `ALL` or
  `ANY`) or `-ENOENT`. By `user_data` it is O(log n), the other keys scan the ring's requests.
- **Fixed files.** `IORING_REGISTER_FILES`, `FILES2` (sparse, tags), `FILES_UPDATE`, `FILES_UPDATE2`,
  `UNREGISTER_FILES`, `FILE_ALLOC_RANGE`; `IOSQE_FIXED_FILE` indexes the table in O(1). The table keeps its own file
  references (closing the descriptor does not matter). `ACCEPT` with `file_index` installs a direct descriptor (also
  `IORING_FILE_INDEX_ALLOC`, which returns the slot and uses a bitmap search), `CLOSE` with `file_index` empties a slot.
  A replaced or removed slot with a tag posts a CQE with the tag as `user_data` (`IORING_FEAT_RSRC_TAGS`).
- **Buffers.** `IORING_REGISTER_BUFFERS`, `BUFFERS2`, `BUFFERS_UPDATE`, `UNREGISTER_BUFFERS` and `READ_FIXED`/`WRITE_FIXED`
  check the range against the registered buffer. Registering pins the pages (`pmm_page_pin`: a reference plus a pin count
  in the page frame, `address_space_pin` faults them in for writing first, bytes count against `RLIMIT_MEMLOCK` per ring) and
  transfers go straight to the pinned pages, so a later `munmap` changes nothing, as on Linux. A fork child gets a copy of a
  pinned private page, the parent keeps the pinned one (Linux `page_needs_cow_for_dma`). A request holds a counted
  reference while it transfers, so unregistering cannot unpin pages under it. `PROVIDE_BUFFERS` and `REMOVE_BUFFERS` keep per-group first-in first-out lists (an AVL tree of
  groups); `IOSQE_BUFFER_SELECT` on READ and RECV takes the oldest buffer, reports it in the CQE (`IORING_CQE_F_BUFFER`,
  id in the upper 16 bits) and gives it back when the try fails or would wait; an empty group gives `-ENOBUFS`.
- **Eventfd.** `IORING_REGISTER_EVENTFD` holds one eventfd that gets a count for every posted CQE (Linux coalesces a batch
  into one; readers see a nonzero count either way). `EVENTFD_ASYNC` signals only for CQEs of requests that complete the way
  an io-wq worker does: `IOSQE_ASYNC` and operations that block the caller because their file has no wait queue; `IORING_CQ_EVENTFD_DISABLED` in the CQ
  flags mutes it; `UNREGISTER_EVENTFD` releases it.
- **Completions.** A full CQ ring keeps CQEs on an overflow list (`IORING_FEAT_NODROP`, `IORING_SQ_CQ_OVERFLOW`) that
  `io_uring_enter` flushes in order; beyond 4096 waiting CQEs one is dropped and counted in `cq.overflow`, as when Linux
  cannot allocate one. `io_uring_enter` with `IORING_ENTER_GETEVENTS` sleeps on the ring's wait queue until
  `min_complete` CQEs are ready, a signal (`EINTR`) or the `EXT_ARG` timeout (`ETIME`), with the optional sigmask
  applied like `ppoll`. The ring file polls readable while CQEs or woken requests wait, writable while the SQ has room.
- **Fork, exec, exit.** The ring file is created close-on-exec (as on Linux). Requests belong to the process that submitted
  them (`io_uring_task`, created at its first submission). A fork child shares the ring file and its memory (the CQEs of
  its submissions reach the parent) but not the requests: it never runs the parent's, and its own are its own. exec closes
  the ring and cancels the process's requests (`-ECANCELED` CQEs, Linux `io_uring_task_cancel`). When a process exits its
  requests complete with `-ECANCELED` as well; Linux leaves them to the ring, but a request whose task is gone could never
  run here. Closing the last reference of the ring file ends the remaining requests without CQEs, drops the files they
  hold and releases every registered resource. `IORING_SETUP_SINGLE_ISSUER` restricts submitting and registering to the
  creating thread (`EEXIST`).
- **Locking.** io_uring still runs under the kernel lock: `io_uring_enter`, `io_uring_register` and the ring file
  operations take it, and so does the return path when task work waits. Its operations call files and sockets that are
  not all `lock_free`, so a lock of its own would rank after the kernel lock that those file calls take inside it.
  The hooks are marked `needs_kernel_lock`: a waker without it leaves the queue to the services thread. Exit and exec
  call `io_uring_task_cancel` without the kernel lock, and it takes the lock itself only when the process ever
  submitted (`OCARINA-SCHED-IOURING-EXIT-RACES`). Locks per ring are left to KLOCK-1
  ([scheduler.md](scheduler.md#removing-the-kernel-lock-klock-1), stage 10).
- **What is refused, and the Linux version it follows.** The UAPI structures come from the Linux 6.18 header; behaviour
  follows Linux 6.6, the newest kernel whose features are implemented (`NO_SQARRAY`, `ASYNC_CANCEL_OP`; `uname` reports
  6.1). Everything else fails the way a kernel without it does, and `IORING_REGISTER_PROBE` leaves it out:
  - opcodes: every opcode past `REMOVE_BUFFERS` and the gaps below it (`SENDMSG`, `RECVMSG`, `TIMEOUT_REMOVE`, `SYNC_FILE_RANGE`,
    `FALLOCATE`, `OPENAT`, `OPENAT2`, `FILES_UPDATE`, `STATX`, `FADVISE`, `MADVISE`, `EPOLL_CTL`, `SPLICE`, `TEE`, `SHUTDOWN`,
    `RENAMEAT`, `UNLINKAT`, `MKDIRAT`, `SYMLINKAT`, `LINKAT`, `MSG_RING`, `SOCKET`, `URING_CMD`, `SEND_ZC`, `SENDMSG_ZC`,
    futex and waitid operations) complete with `-EINVAL`, as do unknown opcodes (255);
  - setup flags: `IOPOLL`, `SQPOLL`, `SQ_AFF`, `ATTACH_WQ`, `R_DISABLED`, `SQE128`, `CQE32`, `REGISTERED_FD_ONLY` and unknown
    bits give `-EINVAL` (so `SQ_WAKEUP`/`SQ_WAIT` never matter and no kernel thread polls a ring);
  - register opcodes: personalities, restrictions, `ENABLE_RINGS`, `IORING_REGISTER_RING_FDS` and `IORING_ENTER_REGISTERED_RING`,
    io-wq affinity and worker counts, ring-based provided buffers (`PBUF_RING`), `SYNC_CANCEL`, `CLOCK`, `CLONE_BUFFERS`, napi,
    `NO_MMAP` and unknown opcodes give `-EINVAL`;
  - SQEs: unknown `IOSQE_` bits and a personality are `-EINVAL`; `SEND`/`RECV` with a destination address (`sendto` style `addr2`)
    and `IORING_RECVSEND_FIXED_BUF` are `-EINVAL`; the `READ`/`WRITE` flags `RWF_DSYNC`, `RWF_SYNC` and `RWF_APPEND` are
    `-EOPNOTSUPP`; a ring cannot wait on its own descriptor (`-EBADF`), its requests would keep its file alive.
  - Differences that are not refusals: `IOSQE_ASYNC` runs the request in the submitting process (it only marks the request
    as a worker completion for `EVENTFD_ASYNC`); there are no io-wq workers, so an operation on a file with no wait queue
    blocks the submitter.
  - `OCARINA-ABI-IO-URING-REJECT-OK` checks these on OcarinaOs and the portable subset (unknown opcode, flag, setup flag,
    register opcode) on Linux; `tools/test/linux_abi/io_uring_test.c` prints one `OCARINA-ABI-IO-URING-<FEATURE>-OK/FAIL/SKIP` marker
    per feature (links, drain, link timeout, fixed files, fixed buffers, provided buffers, eventfd, multishot, cancel, fork,
    exec, reject) and also passes on Linux 6.6.

## File locks
Code: `kernel/compatibility/linux/file/access/file_lock.c`. `fcntl` record locks (`F_GETLK`/`F_SETLK`/`F_SETLKW`), open-file-description locks
(`F_OFD_GETLK`/`F_OFD_SETLK`/`F_OFD_SETLKW`, 36-38) and `flock` (syscall 73) follow Linux `fs/locks.c`.

- **Table:** 64 hash buckets keyed by the vnode pointer (pipes and sockets: the shared pipe or socket object, so locks
  work there too, as on Linux). A context with a range list (POSIX and OFD locks, which conflict with each other), a
  flock list and a `linux_wait_queue_t` exists only while a file has locks or sleepers; each lock is a 48-byte record.
  One sleeping lock, the **file-lock table lock**, protects the table, every context and the wait-for graph, so `flock`
  runs without the kernel lock ([scheduler.md](scheduler.md#lock-order)). No user memory is copied under it.
- **Owners:** POSIX locks belong to the process's fd table (Linux `current->files`) and are dropped by any close of a
  descriptor on that inode and at exit. OFD and flock locks belong to the open file description and are dropped at
  its last close, which looks at the table only if the description ever took one (`locks_owned`). Ranges merge and split; records are allocated before anything changes, so a failure (`ENOLCK`)
  leaves the old locks intact.
- **Waiting:** `F_SETLKW`, `F_OFD_SETLKW` and blocking `flock` sleep on the inode's queue and are woken by unlock,
  close or exit (no polling). A sleeper drops the table lock while it sleeps: it counts itself in the context, which
  keeps the context allocated, and sleeps only while the context's change count still has the value it saw. A signal ends the wait with `-ERESTARTSYS` (EINTR, or a restart with `SA_RESTART`).
  POSIX waits search the wait-for graph (up to 10 steps, as Linux) and return `EDEADLK` on a cycle.
- `F_GETLK` reports the holder's pid, or -1 for an OFD lock. A flock conversion (shared to exclusive) drops the old
  lock first, as on Linux. Errors: `EAGAIN`/`EWOULDBLOCK` on conflict, `EBADF` for a lock type the open mode does not
  allow and for `O_PATH`, `EINVAL` for bad `l_type`/`l_whence` or a nonzero `l_pid` with `F_OFD_*`, `EOVERFLOW`.
- Not done: leases (`F_SETLEASE`), mandatory locks, `/proc/locks`. Test: `OCARINA-ABI-LOCKS-OK` (step 6), and the
  step-9 leak test takes and drops locks.

## Sockets
`socket_syscalls.c` copies addresses, `msghdr` and iovecs (at most `IOV_MAX` = 1024, else `EMSGSIZE`) into the kernel
and calls the socket's `socket_family_operations_t` (`socket.h`): bind, connect, listen, accept, send, receive,
shutdown, name, set_option, get_option. Family sockets are files whose `read` is `socket_file_read`. Blocking follows
Linux: `SO_RCVTIMEO`/`SO_SNDTIMEO` give `EAGAIN` on timeout, a signal gives `EINTR` with a timeout and `ERESTARTSYS`
without (`sock_intr_errno`), and a blocking connect that times out returns `EINPROGRESS`. Calls that can sleep
(`connect`, `accept`, the send and receive calls) hold a reference to the socket file, so a `close` from another thread
cannot free it under them.

**AF_UNIX locking.** The two ends of a connection share a `unix_connection_t`: a sleeping mutex that guards both
rings, the peer pointers, the passed files, `shutdown` and the change to disconnected, so `sendto`, `recvfrom`,
`sendmsg`, `recvmsg`, `read` and `write` run without the kernel lock. A sender waits for room and a receiver waits for
data before taking the mutex; each end's `receive_mutex` keeps one reader's peek, copy and consume together. Files
passed with `SCM_RIGHTS` are collected under the mutex and installed or closed after it is dropped (into the table
held by a reference), so passing a socket end over its own connection cannot deadlock. `MSG_DONTWAIT` is the calling
thread's `call_nonblocking` flag, never the shared file's status flags. The setup calls run without the kernel lock
too: each endpoint has a **state lock** for `bind`, `listen`, `connect` and its accept queue (Linux `unix_state_lock`;
a connecting socket takes its own, then the listener's) and a reference count (Linux `sock_hold`). Lookups by name
take a reference under the socket list lock, and the last reference unlinks the endpoint in the same hold; a listener
that closes while a `connect` holds it is marked `SOCK_ST_CLOSED` under its state lock, so the connect gets
`ECONNREFUSED`, and its queued connections are detached and dropped.

**AF_INET, AF_INET6 and AF_PACKET locking.** These families keep their state in `kernel/net`, so `socket_family.c`
runs every family call under the network stack's own lock and drains looped-back frames before it drops it; their
files are `lock_free`, and a socket that waits drops the network lock ([network-stack.md](network-stack.md#locking)).
Netlink sockets still take the kernel lock (their file is not `lock_free`, so every call's descriptor lookup takes it).

| Family | Notes |
|--------|-------|
| AF_INET `SOCK_STREAM` | TCP options `TCP_NODELAY`, `TCP_MAXSEG`, `TCP_CORK`, `TCP_KEEPIDLE/KEEPINTVL/KEEPCNT`, `TCP_QUICKACK`, `TCP_INFO` (Linux 6.18 `struct tcp_info`, shorter buffers get a prefix); `SO_LINGER`, `SO_ERROR`, `SO_ACCEPTCONN`; `SO_RCVBUF`/`SO_SNDBUF` report the auto-tuned size and setting them stops auto-tuning; poll masks as Linux `tcp_poll` (`POLLRDHUP`, `POLLHUP` only when both directions are shut); `EPIPE` + `SIGPIPE` unless `MSG_NOSIGNAL`; `MSG_WAITALL`, `MSG_PEEK`; backlog clamped to `SOMAXCONN` 4096; `FIONREAD` |
| AF_INET `SOCK_DGRAM` | UDP; `SO_BROADCAST` (else `EACCES`), `IP_PKTINFO` control messages, `IP_RECVERR` (ICMP errors also on unconnected sockets, no error queue), `MSG_TRUNC`, `MSG_PEEK`, `FIONREAD` = next datagram size; `IPPROTO_ICMP` datagram sockets give `EACCES` (default `ping_group_range`) |
| AF_INET `SOCK_RAW` | whole datagrams with the IP header, `IP_HDRINCL`, `ICMP_FILTER` |
| AF_INET6 | `struct sockaddr_in6` (24-byte RFC 2133 form accepted, `sin6_scope_id` picks the interface of a link-local peer and is reported for link-local sources); dual stack: IPv4 peers appear as `::ffff:a.b.c.d` unless `IPV6_V6ONLY` (default 0, `EINVAL` once bound); `IPV6_UNICAST_HOPS`, `IPV6_TCLASS` (-1 = default), `IPV6_RECVPKTINFO` (`IPV6_PKTINFO` control messages), `IPV6_RECVERR`, `IPV6_MTU_DISCOVER`, `IPV6_MTU`; `SOCK_RAW` gets payloads without the IPv6 header, `IPPROTO_ICMPV6` checksums are filled by the kernel (RFC 3542 3.1), `IPV6_CHECKSUM` for other protocols, `ICMP6_FILTER`; `IPPROTO_ICMPV6` datagram sockets give `EACCES` |
| all AF_INET | `SO_REUSEADDR`, `SO_REUSEPORT`, `SO_KEEPALIVE`, `SO_RCVBUF`/`SO_SNDBUF` (stored doubled, as Linux reports them; `*FORCE` variants), `SO_BINDTODEVICE`, `SO_TYPE/DOMAIN/PROTOCOL`, `IP_TTL`, `IP_TOS`, `IP_MTU_DISCOVER`, `IP_MTU` |
| AF_NETLINK `SOCK_RAW`/`SOCK_DGRAM` | `kernel/compatibility/linux/network/netlink/netlink_socket.c`. IPv6 (`rtnetlink_ipv6.c`): `RTM_GETADDR`/`RTM_GETROUTE` dumps for `AF_INET6` (both families for `AF_UNSPEC`), `RTM_NEWADDR`/`RTM_DELADDR` notifications in group 9 (`RTNLGRP_IPV6_IFADDR`), `RTM_NEWADDR` (`IFA_F_NODAD`, `IFA_F_MANAGETEMPADDR`, `IFA_F_NOPREFIXROUTE`; `EEXIST` unless `NLM_F_REPLACE`), `RTM_DELADDR` (`EADDRNOTAVAIL`), `RTM_NEWROUTE` (metric 0 = 1024, `ENETUNREACH` for an unreachable gateway) and `RTM_DELROUTE` (`ESRCH`); other families `EAFNOSUPPORT`. `NETLINK_ROUTE`: `RTM_GETLINK` (dump or one by index/`IFLA_IFNAME`), `RTM_GETADDR` and `RTM_GETROUTE` dumps with Linux attributes (`IFLA_STATS64`, `IFA_CACHEINFO`, routes in table 254, host routes as `RTN_LOCAL` in table 255), packed into 3776-byte datagrams ending in `NLMSG_DONE`; `RTM_NEWLINK` (group 1) and `RTM_NEWADDR`/`RTM_DELADDR` (group 5) notifications; requests `RTM_NEWADDR`/`RTM_DELADDR` (`EEXIST`, `EADDRNOTAVAIL`, `EBUSY` for a second IPv4 address on an interface), `RTM_NEWROUTE`/`RTM_DELROUTE` in the main table (`NLM_F_CREATE`/`EXCL`/`REPLACE` as `fib_table_insert`, `ESRCH` for a missing route), `RTM_NEWLINK` for `IFF_UP`, `IFLA_MTU` and `IFLA_ADDRESS` (`IFLA_PERM_ADDRESS` is reported; creating links is `EOPNOTSUPP`), all `EPERM` without uid 0; `RTM_DELLINK` notifications when an interface goes; other types `EOPNOTSUPP`. `NLM_F_ACK` and error replies as `netlink_ack` (request echoed unless `NETLINK_CAP_ACK`). Port ids hashed per protocol, autobind to the tgid then negative ids; user-to-user unicast and multicast (root). `NETLINK_ADD/DROP_MEMBERSHIP`, `PKTINFO`, `NO_ENOBUFS`, `LIST_MEMBERSHIPS`, `CAP_ACK`, `EXT_ACK`, `GET_STRICT_CHK`; a full receive buffer drops the datagram and the next `recv` gives `ENOBUFS`. `NETLINK_KOBJECT_UEVENT`: the driver model broadcasts every `add`/`remove`/`change`/`bind`/`unbind` to group 1 in the kernel's `action@devpath\0KEY=value\0...` format with `SEQNUM` ([driver-model.md](../drivers/driver-model.md#uevents)); writing an action to a `uevent` file sends a synthetic event, as `udevadm trigger` does. `NETLINK_KOBJECT_UEVENT` binds but has no producer yet; `NETLINK_GENERIC` (`kernel/compatibility/linux/network/netlink/generic_netlink.c`): `nlctrl` (id 16, group `notify`) answers `CTRL_CMD_GETFAMILY` by name or id and dumps every family with its operations and multicast groups, as `ctrl_fill_info`; families get ids from 19 and multicast groups from a bitmap. The kernel registers `ocarina_fw`, the packet filter's rule API ([network-stack.md](network-stack.md#packet-filter)). The Linux driver shim registers `nl80211` and `MAC80211_HWSIM`; their `doit` and `dumpit` run in the shim, dumps continue as the reader drains its socket, and a closed socket sends `NETLINK_URELEASE` to them. `socketpair` gives `EOPNOTSUPP` |
| AF_PACKET `SOCK_RAW`/`SOCK_DGRAM` | `kernel/compatibility/linux/network/packet/packet_socket.c`, root only (`CAP_NET_RAW`). The socket protocol (`htons(ETH_P_*)`, `ETH_P_ALL` for every type) and `bind` with `sockaddr_ll` (`sll_protocol`, `sll_ifindex`) select received frames; the network thread copies each matching Ethernet frame from the frame tap in `kernel/net/core/net.c` into the socket queue (bounded by `SO_RCVBUF`, drops when full). `recvfrom` returns `sockaddr_ll` with source MAC, ifindex and `sll_pkttype` (`PACKET_HOST`, `BROADCAST`, `MULTICAST`, `OTHERHOST`); `SOCK_DGRAM` strips the Ethernet header on receive and builds it from `sll_addr`/`sll_protocol` on send. Interface ioctls work on the socket. Not done: outgoing frames for `ETH_P_ALL` taps, `SOL_PACKET` options (`PACKET_ADD_MEMBERSHIP`, `PACKET_AUXDATA`), `SO_ATTACH_FILTER` (`ENOPROTOOPT`; wpa_supplicant only logs it), `PACKET_MMAP` rings. Users: busybox udhcpd (step 14), the l2_packet socket of wpa_supplicant |
| AF_BLUETOOTH, AF_ALG | Implemented by Linux 6.18 code in the driver shim on the Linux-compat image (`kernel/compatibility/linux/network/driver_socket/`): every call goes through with kernel copies of its buffers, `sendmsg` control messages included (`socket_message_t.send_control`). Without the shim the families give `EAFNOSUPPORT`. read, write, poll, send and receive run without the kernel lock. See [bluetooth.md](../drivers/bluetooth.md#sockets) |

Datagrams sent to a local address are delivered before the send syscall returns. Interface ioctls (`network_ioctl.c`)
use the 40-byte `struct ifreq`: `SIOCGIFNAME`, `SIOCGIFCONF`, `SIOCGIFFLAGS`, `SIOCGIFADDR`, `SIOCGIFBRDADDR`,
`SIOCGIFNETMASK`, `SIOCGIFMETRIC`, `SIOCGIFMTU`, `SIOCGIFHWADDR`, `SIOCGIFINDEX`, `SIOCGIFTXQLEN`, and as uid 0
`SIOCSIFFLAGS`, `SIOCSIFADDR`, `SIOCSIFNETMASK`, `SIOCSIFMTU`, `SIOCSIFHWADDR` (`EADDRNOTAVAIL` for a multicast or zero address, as `eth_validate_addr`). `lo` is always index 1.

AF_UNIX names: `bind` on a path creates an `S_IFSOCK` file (mode `0777 & ~umask`; an existing name gives `EADDRINUSE`)
and `connect` looks the path up like Linux: a socket file without a listener gives `ECONNREFUSED`, a missing one
`ENOENT`. Listeners on files are found through a hash table keyed by the vnode; abstract (`\0name`) and kernel-side
names keep the name list. `unlink` removes the name only. Files passed with `SCM_RIGHTS` belong to the bytes of the
`sendmsg` that carried them, as on Linux: a receive stops at the end of that message and returns its files, so they
never arrive with an earlier or later request (wineserver relies on this); `read` and a receive without room for the
control message close them (`MSG_CTRUNC`), `MSG_PEEK` installs new descriptors and leaves them queued.

## signalfd
`signalfd4` (289) and `signalfd` (282) follow Linux `fs/signalfd.c`. The mask must be 8 bytes; SIGKILL and SIGSTOP are
dropped from it; fd `-1` makes a new file, a signalfd's fd gets the new mask, any other fd gives `EINVAL`. A read takes
128-byte `struct signalfd_siginfo` records from the reading thread's pending set and then the process's shared set
(`signal_dequeue`, the same code signal delivery uses), waits only for the first record and gives `EINVAL` below 128 bytes.
Like Linux, readiness belongs to the process that reads or polls: each signalfd sits on the list of the last process that
did (`linux_process_t.signalfds`), and `signal_send_thread`/`signal_send_process` wake only that process's signalfds whose
mask holds the signal (`signalfd_notify`). The list is emptied when the process is freed. The lists change under the
process lock and the files are `lock_free`; a released signalfd leaves the deferred wake-up list before it is freed.
Checked by `OCARINA-ABI-SIGNALFD`.

## memfd seals
`fcntl` `F_ADD_SEALS` (1033) and `F_GET_SEALS` (1034) work on memfds (`VNODE_FLAG_SEALABLE`, seals in `vnode_t.seals`),
as in Linux `mm/memfd.c`. A memfd starts with mode 0777 and `F_SEAL_SEAL` unless `MFD_ALLOW_SEALING` is given;
`MFD_NOEXEC_SEAL` gives mode 0666 and `F_SEAL_EXEC`; `MFD_EXEC` with it is `EINVAL`. Adding seals needs a writable file
(`EPERM`) and no `F_SEAL_SEAL`; `F_SEAL_EXEC` on a file with execute bits adds the write and size seals. The VFS enforces them:
`vfs_write` refuses writes under `F_SEAL_WRITE`/`F_SEAL_FUTURE_WRITE` and past the end under `F_SEAL_GROW`, `vfs_truncate`
refuses shrinking and growing, `vfs_set_attributes` refuses changing execute bits under `F_SEAL_EXEC`, all with `EPERM`.
Shared file regions that may become writable count in `vnode_t.writable_mappings` (Linux `i_mmap_writable`, kept by
`region_vnode_take`/`region_vnode_drop` in `address_space.c`), so `F_SEAL_WRITE` gives `EBUSY` while one exists. Under a write
seal a writable shared `mmap` is `EPERM` and a read-only one cannot be made writable by `mprotect` (`EACCES`), as since
Linux 6.7. Checked by `OCARINA-ABI-MEMFD-SEALS`.

## Real-time clock
`/dev/rtc0` (and the link `/dev/rtc`, character device 252:0, mode 0600) is the CMOS clock, kept in UTC, as Linux
`drivers/rtc/dev.c` (`kernel/hal/platform/time/rtc_device.c`). `RTC_RD_TIME` fills a `struct rtc_time`; `RTC_SET_TIME`
needs `CAP_SYS_TIME` (`EACCES` without it), checks the fields as `rtc_valid_tm` does (`EINVAL`) and writes the clock
(`[RTC] set to <date> UTC` on the serial port); other requests give `ENOTTY`. The time daemon and the setup wizard's
Date and time page use it after setting `CLOCK_REALTIME` ([time-sync.md](../desktop/time-sync.md)).

## Known gaps
- Sleeps use nanosecond deadlines, but poll/epoll/futex/timerfd timeouts round to 10 ms ticks. `CLOCK_REALTIME` starts
  from the CMOS clock. The vDSO reads the clock only when the TSC is the clock source ([vDSO](#vdso)).
- No FIFOs (`mknod`, `mkfifo`), no hard links, no ptrace, only cgroup, UTS and IPC namespaces ([process-management.md](process-management.md#namespaces-namespacec-uts_namespacec-ipc_namespacec)), no `/proc/loadavg`.
- Threads run on all CPUs. Time, identity, futex and sleep calls and anonymous page faults run without the kernel
  lock; the other system calls (files, sockets, `mmap`, processes) still take it, so they are serialized
  ([scheduler.md](scheduler.md#removing-the-kernel-lock-klock-1)).

## Missing for Steam and Proton
Audit of 2026-12-15 against the registered syscall numbers (`SYSCALL(table, n, ...)`). Ordered by what blocks most.
Not implemented here, and owned by other tickets: processes and namespaces, io_uring and cgroups, boot and logging, the device model.

- **Sockets:** `AF_UNIX` only has `SOCK_STREAM`; `SOCK_DGRAM` (syslog, `/dev/log`) and `SOCK_SEQPACKET` (Chromium zygote and
  Steam's CEF helpers, systemd) give `EPROTONOSUPPORT`, as do `socketpair` of those types.
- **`/proc`** still lacks per-process `smaps` and `mem`. The process directories expose `mountinfo` through a
  shared mount table until mount namespaces are available. See [process management](process-management.md).
- **Files:** `link`/`linkat` (hard links), `mknod`/`mknodat` (FIFOs, which Wine and Steam create), `utimes`/`futimesat`/`utime`,
  the xattr family (188-199, Wine's DOS attributes fall back to none), `openat2`, `splice`/`tee`/`vmsplice`, `mincore`, `fadvise` has no
  effect, `fallocate` reserves no space, flock and OFD locks exist, no `fanotify`, no `name_to_handle_at`.
- **Mounts (needed by bubblewrap/pressure-vessel, owner: process/namespaces):** Mounting and unmounting (`umount2` without flags) a block device works. Missing features include `MNT_DETACH`, `pivot_root`, `chroot`,
  the new mount API (428-433), mount and user namespaces and `seccomp` (317). UTS and IPC support `unshare` and `setns`.
  `prctl(PR_SET_NO_NEW_PRIVS)` and `capset` exist.
- **Processes:** `pidfd_open` (434), `pidfd_send_signal` (424), `pidfd_getfd` (438), `ptrace` (101, Wine's debugger and crash
  handlers), `process_vm_readv`/`writev` (310/311), `kcmp`, `prctl` `PR_SET_PDEATHSIG`/`PR_SET_PTRACER` unchecked, `rseq` (334, glibc
  tolerates `ENOSYS`), `membarrier` (324, Wine falls back to `mprotect`), `userfaultfd`, `perf_event_open`, `bpf`.
- **Time and IPC:** `setitimer`/`getitimer`/`alarm`/`pause` (36-38, 34), POSIX timers (`timer_create` family 222-226), System V
  shared memory, semaphores and queues (29-31, 64-71; X11 MIT-SHM), `mbind`/`set_mempolicy`/`get_mempolicy` (237-239),
  `ioprio_*`, `sched_setattr`/`sched_getattr` (314/315), POSIX AIO (`io_setup` 206-210).
- **Present and tested for games:** clone3, futex_waitv, PI futexes, `/dev/ntsync`, io_uring, cgroup v2, memfd with seals, eventfd, timerfd, signalfd,
  epoll, SCM_RIGHTS and SCM_CREDENTIALS, `statx`, `statfs`, `sendfile`, `copy_file_range`, `fallocate`, `close_range`, 100,000+ descriptors.
