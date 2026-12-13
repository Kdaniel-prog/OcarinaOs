# Linux ABI (phase H5)

The Linux personality runs unmodified static x86_64 Linux programs: glibc and musl binaries, busybox, and the
userspace compositor and setup client. The code is in `kernel/linux/`. Struct layouts, flags and errno values come from
the Linux x86_64 UAPI headers. They live in `kernel/linux/linux_uapi.h`, and nothing there is invented.

`make test` step 6 boots a QEMU `pc` machine with two IDE disks: an ext4 disk (busybox, the ABI test, an autostart
script) and a FAT32 disk. `tools/test/linux_abi_test.c` is built with glibc `-static` when the test runs and prints one
`OCARINA-ABI-<AREA>-OK` line per area. See [testing.md](testing.md).

## Layout
| File | Contents |
|------|----------|
| `syscall.c` | Entry from `syscall_entry` with a `trap_frame_t`. Routes NT and Mach by personality, otherwise uses the Linux table (`SYSCALL(table, number, handler)`). Delivers pending signals on the way out. |
| `task.c/h` | `linux_process_t` (pid, pgid, sid, credentials, fd table, address space, signal actions, children) and `linux_thread_t` (tid, signal mask, clear_child_tid, robust list, wait entry, futex waiter). `linux_spawn` starts a program from a VFS path. |
| `process_syscalls.c` | clone/clone3/fork/vfork, execve/execveat, exit/exit_group, wait4/waitid, ids, pgid/sessions, arch_prctl, set_tid_address, prctl |
| `exec.c`, `elf_loader.c/h` | execve: `#!` scripts, ELF64 static and `PT_INTERP` (dynamic loader) images, the initial stack with argv/envp/auxv |
| `address_space.c/h`, `memory_syscalls.c` | Memory regions, demand paging, copy-on-write fork. mmap/munmap/mprotect/mremap/brk/madvise. |
| `signal.c` | sigaction, masks, pending `siginfo`, delivery with an `rt_sigframe` (`ucontext` + FXSAVE area), sigreturn, sigaltstack, kill/tkill/tgkill, default actions |
| `futex.c` | FUTEX_WAIT/WAKE/REQUEUE/CMP_REQUEUE/WAIT_BITSET/WAKE_BITSET (private and shared), robust list cleanup (`FUTEX_OWNER_DIED`) at exit and exec |
| `fd.c/h` | Open file objects (shared by `dup` and `fork`), fd tables with `FD_CLOEXEC`, `file_wait_ready` |
| `file_syscalls.c` | Files and directories over the VFS, `*at` calls, statx, getdents64, `/proc/self/{exe,cwd,fd/N}` links |
| `pipe.c/h`, `unix_socket.c/h`, `socket_syscalls.c`, `socket.h` | 16 KiB pipes; AF_UNIX stream sockets with `SCM_RIGHTS`; generic socket syscalls that dispatch to a socket family ([Sockets](#sockets)) |
| `inet_socket.c/h`, `tcp_socket.c`, `network_ioctl.c` | AF_INET families (UDP and raw, TCP) over `kernel/net`, `SIOCGIF*`/`SIOCSIF*` ioctls ([network-stack.md](network-stack.md)) |
| `poll_syscalls.c`, `event_syscalls.c` | poll/ppoll/select/pselect6/epoll; eventfd/eventfd2, timerfd, memfd_create |
| `time.c`, `system_syscalls.c` | clocks, nanosleep, clock setting and NTP adjustment; uname, sysinfo, rlimits, getrandom (ChaCha20 generator, [security.md](security.md#random-numbers-sec-5)) |
| `umip.c` | SGDT/SIDT/SMSW emulation under UMIP, like Linux |
| `scheduler_syscalls.c` | sched_yield, affinity, getcpu, nice; the signal check for interrupt returns ([scheduler.md](scheduler.md)) |
| `wait.c/h` | The block and wake primitive (see Blocking) |

## Syscall coverage
| Area | Syscalls | Status |
|------|----------|--------|
| Threads | clone (CLONE_VM/FS/FILES/SIGHAND/THREAD/SETTLS/PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID/VFORK/PARENT; SYSVSEM, PTRACE, UNTRACED, DETACHED and IO are accepted; namespace, pidfd and cgroup flags fail with `EINVAL`), clone3, set_tid_address, gettid, arch_prctl (ARCH_SET_FS/GET_FS), set/get_robust_list, exit, exit_group, tkill, tgkill | done |
| Futex | futex: WAIT, WAKE, REQUEUE, CMP_REQUEUE, WAIT_BITSET, WAKE_BITSET, with and without FUTEX_PRIVATE_FLAG | done; no PI futexes |
| Processes | fork, vfork, execve, execveat, personality (ADDR_NO_RANDOMIZE), wait4, waitid (`__WALL`, `__WCLONE`, WNOHANG, WUNTRACED), getpid, getppid, setpgid, getpgid, getpgrp, setsid, getsid, umask, prctl (PR_SET_NAME/GET_NAME), getrusage | done |
| Scheduling | sched_yield, sched_setaffinity, sched_getaffinity (real 64-CPU masks), getcpu, getpriority, setpriority (nice per thread, EEVDF weights) | done; no SCHED_FIFO/SCHED_RR |
| Credentials | getuid/getgid/geteuid/getegid, setuid/setgid/setreuid/setregid/setresuid/setresgid, getresuid/getresgid, getgroups | single user: values are stored, nothing is checked |
| Signals | rt_sigaction (SA_SIGINFO, SA_RESTART, SA_NODEFER, SA_RESETHAND, SA_ONSTACK, SA_RESTORER), rt_sigprocmask, rt_sigpending, rt_sigtimedwait, rt_sigsuspend, rt_sigreturn, sigaltstack, kill (pid, 0, -1, -pgid) | done; SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGTRAP from CPU faults; SIGCHLD on child exit |
| Memory | mmap (anonymous, file, MAP_SHARED, MAP_SHARED_VALIDATE, MAP_PRIVATE, MAP_FIXED, MAP_FIXED_NOREPLACE, MAP_GROWSDOWN; other flags are ignored), munmap, mprotect, mremap, brk, madvise (MADV_DONTNEED zeroes), mlock/munlock (accepted) | done; copy-on-write fork, private file pages shared through the page cache |
| Files | read, write, pread64, pwrite64, readv, writev, preadv, pwritev, open, openat, creat, close, close_range, lseek, stat, fstat, lstat, newfstatat, statx, access, faccessat, faccessat2, getdents64, truncate, ftruncate, mkdir(at), rmdir, unlink(at), rename(at/at2), symlink(at), readlink(at), chdir, fchdir, getcwd, utimensat, sync, syncfs, fsync, fdatasync, ioctl (TCGETS, TIOCGWINSZ, FIONBIO, FIOCLEX, FIONCLEX, FIONREAD), chmod/fchmod/fchmodat, chown/lchown/fchownat | done; `stat`/`statx` report `st_rdev` for device nodes (DRM 226:0 and 226:128); modes and owners are kept in memory only, nothing checks them; the sync calls write the filesystem back and flush the disk cache ([filesystems.md](filesystems.md#durability-and-corrupt-disks)) |
| Descriptors | dup, dup2, dup3, fcntl (F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_GETLK, F_SETLK, F_SETLKW, F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW), flock, pipe, pipe2 | done; locks see [File locks](#file-locks) |
| Events | poll, ppoll, select, pselect6, epoll_create(1), epoll_ctl, epoll_wait, epoll_pwait, epoll_pwait2, eventfd, eventfd2 (EFD_SEMAPHORE, EFD_NONBLOCK, EFD_CLOEXEC), timerfd_create/settime/gettime (TFD_TIMER_ABSTIME), memfd_create | done; level-triggered epoll, EPOLLET and EPOLLONESHOT are accepted |
| Sockets | socket, socketpair, bind, listen, accept, accept4, connect, sendto, recvfrom, sendmsg, recvmsg, sendmmsg, recvmmsg (MSG_WAITFORONE), shutdown, getsockname, getpeername, setsockopt, getsockopt | AF_UNIX stream done; AF_INET `SOCK_STREAM` (TCP), `SOCK_DGRAM` (UDP), `SOCK_RAW` done ([Sockets](#sockets)); AF_NETLINK `NETLINK_ROUTE` done, uevent and generic netlink sockets without producers ([Sockets](#sockets)) |
| Time | clock_gettime (MONOTONIC, REALTIME, BOOTTIME, *_RAW, *_COARSE, PROCESS/THREAD_CPUTIME_ID), clock_getres, clock_nanosleep (TIMER_ABSTIME), nanosleep, gettimeofday, time, clock_settime, settimeofday, adjtimex, clock_adjtime | done; nanosecond clocks, sleeps wake within about 0.3 ms; no vDSO. Setting the clock needs uid 0 (`EPERM` otherwise). adjtimex keeps the NTP fields (status, frequency, errors, time constant, TAI): `ADJ_SETOFFSET` and `clock_settime` step the clock, `ADJ_FREQUENCY` changes its rate (at most 500 ppm), `ADJ_OFFSET` (with `STA_PLL`) and `ADJ_OFFSET_SINGLESHOT` slew at 500 ppm; there is no PLL/FLL loop, so an NTP client converges by its own corrections. The CMOS clock is not written back |
| System | uname, sysinfo, getrlimit, setrlimit, prlimit64, getrandom | done |
| OcarinaOs | 400 `shm_create` | private extension for the compositor's shared buffers |

Unknown syscall numbers return `-ENOSYS`.

**User memory and hostile input.** Syscalls touch user memory only through `copy_from_user`, `copy_to_user` and
friends, which return `-EFAULT` for bad pointers, and every return to user mode checks the register state. The
address-space limit is `USER_SPACE_END = 0x7FFFFFFFF000` and `MAP_FIXED` below 64 KiB fails with `EPERM`. See
[security.md](security.md).

## Threads and processes
`clone` with `CLONE_VM` shares the address space. Without it, the child gets a copy (`address_space_clone`): private
pages become **copy-on-write** (both PTEs read-only with the `PTE_COPY_ON_WRITE` software bit and one more page
reference), shared mappings stay shared. The first write fault copies the page, or just makes it writable again when
the faulting space holds the last reference. `CR0.WP` is set, so a syscall writing to user memory takes the same fault.
Private file mappings (ELF segments, shared libraries) map whole file pages read-only and copy-on-write from
`vnode_ops.read_page`: the boot-module page for glibc in `/lib`, the ramfs page, or the page cache for ext4/FAT, so
every process shares one copy until it writes (see [memory.md](memory.md#user-memory-copy-on-write-and-the-page-cache)).
Futex waiters on private memory are keyed by (address space, virtual address), because copy-on-write moves the page;
on shared memory by physical address. `CLONE_THREAD` puts the thread in the caller's thread group: `getpid`
returns the group leader's pid, and `exit_group` or a fatal signal ends every thread. A new kernel thread starts in
`thread_entry_trampoline` like every other thread. The child's `trap_frame_t` sits just below its kernel stack top, and
`linux_thread_start` returns to user mode through it. The FS base (TLS) and the FXSAVE area are saved and restored per
thread in `switch_to` (`kernel/sched/sched.c`).

`execve` reads the file from the VFS and replaces the address space. It closes `FD_CLOEXEC` descriptors, resets
handled signals to default and wakes a `vfork` parent. At exit and at exec a thread does what Linux's `mm_release` does
(`linux_thread_release_user_memory`): it walks its robust list (at most 2048 entries) and marks every lock word it still
owns with `FUTEX_OWNER_DIED`, waking one waiter; then, if another thread or a `vfork` parent shares the memory, it writes 0
to `clear_child_tid` and futex-wakes it. Both fields are cleared first, and a fault on either write is skipped, so a bad
address cannot crash the kernel or reach the next image. Then the process becomes a zombie, orphaned children are detached (zombies among them are freed; there is no init reaper yet), and the parent gets
SIGCHLD and is woken in `wait4`.

## Signals
Each process has 64 `sigaction` slots. Each thread has a mask, a pending set and one `siginfo` per signal (the
process has a shared pending set too). A signal sent twice before delivery is delivered once, real-time signals too. Signals go out on the way back to user mode, after a syscall or an exception. The kernel
builds an `rt_sigframe` (return address = `sa_restorer`, `siginfo_t`, `ucontext_t` with the FXSAVE state) on the user
stack or the alternate stack. A blocked syscall returns `-EINTR`. It is restarted when the handler has `SA_RESTART` and
the call returned `-ERESTARTSYS`. CPU faults in user mode become SIGSEGV (`SEGV_MAPERR`/`SEGV_ACCERR`), SIGBUS, SIGFPE,
SIGILL or SIGTRAP through `idt_set_exception_hook`.

## Memory
`address_space_t` keeps a sorted list of regions (start, end, protection, flags, backing vnode and offset). Pages are
mapped on first touch by `address_space_handle_fault`. File mappings read from the vnode on fault. `MAP_SHARED` file
mappings of mappable vnodes (memfd, `/dev/shm`, `/dev/fb0`) map the backing pages themselves, so writes show up in the
file. `brk` grows a dedicated heap region.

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
([security.md](security.md#random-numbers-sec-5)). `personality(2)` (syscall 135) stores the value per process,
inherited by `fork` and kept across `execve`; only `ADDR_NO_RANDOMIZE` has an effect (Wine's preloader and
`setarch -R` use it). The base is page-aligned only: segments with `p_align` above 4 KiB are not aligned further.

## Blocking
`wait.c` is the one block/wake primitive of the personality. It sits on two scheduler calls:
`sched_block_current(deadline)` blocks the current thread until `sched_wake(thread)` or until the deadline in
nanoseconds (the thread's own timer event on a one-shot per-CPU timer queue, see [scheduler.md](scheduler.md)).
`linux_sleep_until(nanoseconds)` sleeps to an exact deadline; `linux_sleep(tick)` and the poll, futex and timerfd
timeouts still count in 10 ms ticks.

- `linux_wait_queue_t` is a list of `linux_wait_entry_t`. The entry is embedded in `linux_thread_t`, so waiting
  never allocates. `linux_wait_queue_sleep` returns `WAIT_WOKEN`, `WAIT_INTERRUPTED` (a signal is pending) or
  `WAIT_TIMED_OUT`. Futexes, `wait4` and vfork use their own queues.
- File readiness (pipes, sockets, eventfd, timerfd, epoll) uses one global queue: `linux_io_wait(deadline)` and
  `linux_io_notify()`. Waiters re-check their condition after every notify. `file_wait_ready(file, events)` turns this
  into blocking read/write with `O_NONBLOCK` (`-EAGAIN`) and signal (`-ERESTARTSYS`) handling. Timers (timerfd,
  sockets whose peer lives in the kernel, the TCP/IP stack) have no notify source yet, so those waiters also wake on
  the next tick that matters.

**Unifying with platform wait queues.** The platform `wait_queue_t` (`kernel/sched/sched.h`, see
[drivers/platform.md](drivers/platform.md)) checks a condition under its own spinlock and cannot time out or be
interrupted. `wait.c` needs no lock of its own today because every caller holds the kernel lock. When it gains a deadline and a "signal pending" check, `linux_wait_queue_t` can become a thin wrapper:
`linux_wait_queue_sleep` would call `wait_queue_wait` with a condition that reads `entry->woken` or the pending signal
mask. `linux_io_notify` would be replaced by per-file queues that drivers wake from their interrupt handlers.

## File locks
Code: `kernel/linux/file_lock.c`. `fcntl` record locks (`F_GETLK`/`F_SETLK`/`F_SETLKW`), open-file-description locks
(`F_OFD_GETLK`/`F_OFD_SETLK`/`F_OFD_SETLKW`, 36-38) and `flock` (syscall 73) follow Linux `fs/locks.c`.

- **Table:** 64 hash buckets keyed by the vnode pointer (pipes and sockets: the shared pipe or socket object, so locks
  work there too, as on Linux). A context with a range list (POSIX and OFD locks, which conflict with each other), a
  flock list and a `linux_wait_queue_t` exists only while a file has locks or sleepers; each lock is a 48-byte record.
  The kernel lock protects the table, like the rest of `kernel/linux`.
- **Owners:** POSIX locks belong to the process's fd table (Linux `current->files`) and are dropped by any close of a
  descriptor on that inode and at exit. OFD and flock locks belong to the open file description and are dropped at
  its last close. Ranges merge and split; records are allocated before anything changes, so a failure (`ENOLCK`)
  leaves the old locks intact.
- **Waiting:** `F_SETLKW`, `F_OFD_SETLKW` and blocking `flock` sleep on the inode's queue and are woken by unlock,
  close or exit (no polling). A signal ends the wait with `-ERESTARTSYS` (EINTR, or a restart with `SA_RESTART`).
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
without (`sock_intr_errno`), and a blocking connect that times out returns `EINPROGRESS`.

| Family | Notes |
|--------|-------|
| AF_INET `SOCK_STREAM` | TCP options `TCP_NODELAY`, `TCP_MAXSEG`, `TCP_CORK`, `TCP_KEEPIDLE/KEEPINTVL/KEEPCNT`, `TCP_QUICKACK`; `SO_LINGER`, `SO_ERROR`, `SO_ACCEPTCONN`; poll masks as Linux `tcp_poll` (`POLLRDHUP`, `POLLHUP` only when both directions are shut); `EPIPE` + `SIGPIPE` unless `MSG_NOSIGNAL`; `MSG_WAITALL`, `MSG_PEEK`; backlog clamped to `SOMAXCONN` 4096; `FIONREAD` |
| AF_INET `SOCK_DGRAM` | UDP; `SO_BROADCAST` (else `EACCES`), `IP_PKTINFO` control messages, `IP_RECVERR` (ICMP errors also on unconnected sockets, no error queue), `MSG_TRUNC`, `MSG_PEEK`, `FIONREAD` = next datagram size; `IPPROTO_ICMP` datagram sockets give `EACCES` (default `ping_group_range`) |
| AF_INET `SOCK_RAW` | whole datagrams with the IP header, `IP_HDRINCL`, `ICMP_FILTER` |
| all AF_INET | `SO_REUSEADDR`, `SO_REUSEPORT`, `SO_KEEPALIVE`, `SO_RCVBUF`/`SO_SNDBUF` (stored doubled, as Linux reports them; `*FORCE` variants), `SO_BINDTODEVICE`, `SO_TYPE/DOMAIN/PROTOCOL`, `IP_TTL`, `IP_TOS`, `IP_MTU_DISCOVER`, `IP_MTU` |
| AF_NETLINK `SOCK_RAW`/`SOCK_DGRAM` | `kernel/linux/netlink_socket.c`. `NETLINK_ROUTE`: `RTM_GETLINK` (dump or one by index/`IFLA_IFNAME`), `RTM_GETADDR` and `RTM_GETROUTE` dumps with Linux attributes (`IFLA_STATS64`, `IFA_CACHEINFO`, routes in table 254, host routes as `RTN_LOCAL` in table 255), packed into 3776-byte datagrams ending in `NLMSG_DONE`; `RTM_NEWLINK` (group 1) and `RTM_NEWADDR`/`RTM_DELADDR` (group 5) notifications; other types `EOPNOTSUPP`. `NLM_F_ACK` and error replies as `netlink_ack` (request echoed unless `NETLINK_CAP_ACK`). Port ids hashed per protocol, autobind to the tgid then negative ids; user-to-user unicast and multicast (root). `NETLINK_ADD/DROP_MEMBERSHIP`, `PKTINFO`, `NO_ENOBUFS`, `LIST_MEMBERSHIPS`, `CAP_ACK`, `EXT_ACK`, `GET_STRICT_CHK`; a full receive buffer drops the datagram and the next `recv` gives `ENOBUFS`. `NETLINK_KOBJECT_UEVENT` binds but has no producer yet; `NETLINK_GENERIC` answers `nlctrl` with `ENOENT` (no families until it reaches the shim). `socketpair` gives `EOPNOTSUPP` |

Datagrams sent to a local address are delivered before the send syscall returns. Interface ioctls (`network_ioctl.c`)
use the 40-byte `struct ifreq`: `SIOCGIFNAME`, `SIOCGIFCONF`, `SIOCGIFFLAGS`, `SIOCGIFADDR`, `SIOCGIFBRDADDR`,
`SIOCGIFNETMASK`, `SIOCGIFMETRIC`, `SIOCGIFMTU`, `SIOCGIFHWADDR`, `SIOCGIFINDEX`, `SIOCGIFTXQLEN`, and as uid 0
`SIOCSIFFLAGS`, `SIOCSIFADDR`, `SIOCSIFNETMASK`, `SIOCSIFMTU`. `lo` is always index 1.

## Known gaps
- Sleeps use nanosecond deadlines, but poll/epoll/futex/timerfd timeouts round to 10 ms ticks. `CLOCK_REALTIME` starts
  from the CMOS clock. There is no vDSO, so `clock_gettime` is a syscall and takes the kernel lock.
- Kernel-side AF_UNIX peers (the in-kernel Wayland server) are re-polled every tick.
- No FIFOs (`mknod`, `mkfifo`), no `statfs`, no `inotify`, no `signalfd`, no ptrace, no namespaces.
- Threads run on all CPUs, but kernel code runs under one kernel lock, so syscalls are serialized
  ([scheduler.md](scheduler.md)).
