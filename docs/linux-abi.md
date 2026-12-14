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
| `address_space.c/h`, `memory_syscalls.c` | Memory regions, demand paging, copy-on-write fork. mmap/munmap/mprotect/mremap/brk/madvise/msync. |
| `signal.c` | sigaction, masks, pending `siginfo`, delivery with an `rt_sigframe` (`ucontext` + FXSAVE area), sigreturn, sigaltstack, kill/tkill/tgkill, default actions |
| `futex.c` | FUTEX_WAIT/WAKE/WAKE_OP/REQUEUE/CMP_REQUEUE/WAIT_BITSET/WAKE_BITSET (private and shared) on 256 hashed buckets, robust list cleanup (`FUTEX_OWNER_DIED`) at exit and exec |
| `fd.c/h` | Open file descriptions (`open_file_t`, Linux `struct file`: vnode and dentry references, offset, flags; shared by `dup`, `fork` and `SCM_RIGHTS`), fd tables with `FD_CLOEXEC`, `fd_get_reference` for syscalls that sleep, `file_wait_ready` |
| `file_syscalls.c` | Files and directories over the VFS, `*at` calls, statx, getdents64, `/proc/self/{exe,cwd,fd/N}` links |
| `pipe.c/h`, `unix_socket.c/h`, `socket_syscalls.c`, `socket.h` | 16 KiB pipes (writes up to `PIPE_BUF` = 4096 bytes are atomic; the write end polls writable with 4096 bytes free, as on Linux); AF_UNIX stream sockets with `SCM_RIGHTS`; generic socket syscalls that dispatch to a socket family ([Sockets](#sockets)) |
| `inet_socket.c/h`, `tcp_socket.c`, `network_ioctl.c` | AF_INET families (UDP and raw, TCP) over `kernel/net`, `SIOCGIF*`/`SIOCSIF*` ioctls ([network-stack.md](network-stack.md)) |
| `poll_syscalls.c`, `event_syscalls.c` | poll/ppoll/select/pselect6/epoll; eventfd/eventfd2, timerfd, memfd_create |
| `io_uring.c`, `io_uring_uapi.h` | io_uring_setup/enter/register, the shared rings and the operations (see [io_uring](#io_uring)) |
| `time.c`, `system_syscalls.c` | clocks, nanosleep, clock setting and NTP adjustment; uname, sysinfo, rlimits, getrandom (ChaCha20 generator, [security.md](security.md#random-numbers-sec-5)) |
| `umip.c` | SGDT/SIDT/SMSW emulation under UMIP, like Linux |
| `scheduler_syscalls.c` | sched_yield, affinity, getcpu, nice; the signal check for interrupt returns ([scheduler.md](scheduler.md)) |
| `wait.c/h` | The block and wake primitive (see Blocking) |

## Syscall coverage
| Area | Syscalls | Status |
|------|----------|--------|
| Threads | clone (CLONE_VM/FS/FILES/SIGHAND/THREAD/SETTLS/PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID/VFORK/PARENT; SYSVSEM, PTRACE, UNTRACED, DETACHED and IO are accepted; namespace, pidfd and cgroup flags fail with `EINVAL`), clone3, set_tid_address, gettid, arch_prctl (ARCH_SET_FS/GET_FS), set/get_robust_list, exit, exit_group, tkill, tgkill | done |
| Futex | futex: WAIT, WAKE, WAKE_OP, REQUEUE, CMP_REQUEUE, WAIT_BITSET, WAKE_BITSET, with and without FUTEX_PRIVATE_FLAG | done; no PI futexes |
| Processes | fork, vfork, execve, execveat, personality (ADDR_NO_RANDOMIZE), wait4, waitid (`__WALL`, `__WCLONE`, WNOHANG, WUNTRACED), getpid, getppid, setpgid, getpgid, getpgrp, setsid, getsid, umask, prctl (PR_SET_NAME/GET_NAME), getrusage | done |
| Scheduling | sched_yield, sched_setaffinity, sched_getaffinity (real 64-CPU masks), getcpu, getpriority, setpriority (nice per thread, EEVDF weights) | done; no SCHED_FIFO/SCHED_RR |
| Credentials | getuid/getgid/geteuid/getegid, setuid/setgid/setreuid/setregid/setresuid/setresgid, getresuid/getresgid, getgroups | single user: values are stored, nothing is checked |
| Signals | rt_sigaction (SA_SIGINFO, SA_RESTART, SA_NODEFER, SA_RESETHAND, SA_ONSTACK, SA_RESTORER), rt_sigprocmask, rt_sigpending, rt_sigtimedwait, rt_sigsuspend, rt_sigreturn, sigaltstack, kill (pid, 0, -1, -pgid) | done; SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGTRAP from CPU faults; SIGCHLD on child exit |
| Memory | mmap (anonymous, file, MAP_SHARED, MAP_SHARED_VALIDATE, MAP_PRIVATE, MAP_FIXED, MAP_FIXED_NOREPLACE, MAP_GROWSDOWN; other flags are ignored), munmap, mprotect, mremap, brk, madvise (MADV_DONTNEED zeroes), msync (MS_SYNC, MS_ASYNC, MS_INVALIDATE), mlock/munlock (accepted) | done; copy-on-write fork, private file pages shared through the page cache, shared disk-file mappings written back by msync and fsync |
| Files | read, write, pread64, pwrite64, readv, writev, preadv, pwritev, open, openat, creat, close, close_range (`CLOSE_RANGE_CLOEXEC`, `CLOSE_RANGE_UNSHARE`), lseek, stat, fstat, lstat, newfstatat, statx, access, faccessat, faccessat2, getdents64, truncate, ftruncate, mkdir(at), rmdir, unlink(at), rename(at/at2), symlink(at), readlink(at), chdir, fchdir, getcwd, utimensat, sync, syncfs, fsync, fdatasync, ioctl (TCGETS, TIOCGWINSZ, FIONBIO, FIOCLEX, FIONCLEX, FIONREAD), chmod/fchmod/fchmodat, chown/lchown/fchownat | done; `pread`/`pwrite`/`preadv`/`pwritev` never move the shared file offset (`pwrite` appends on `O_APPEND` files, as on Linux); paths keep `..` until the walk has resolved the symlinks before it, and the cwd is stored as the canonical name of its dentry; a last component of `.` or `..` gives the Linux errors (`rmdir`: EINVAL/ENOTEMPTY, `unlink`: EISDIR, create: EEXIST, rename: EBUSY); `rename` refuses a directory into its own subtree (EINVAL) and mismatched types (ENOTDIR/EISDIR); `stat`/`statx` report `st_rdev` for device nodes (DRM 226:0 and 226:128); modes and owners are kept in memory only, nothing checks them; the sync calls write the filesystem back and flush the disk cache ([filesystems.md](filesystems.md#durability-and-corrupt-disks)) |
| Descriptors | dup, dup2, dup3, fcntl (F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_GETLK, F_SETLK, F_SETLKW, F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW), flock, pipe, pipe2 | done; locks see [File locks](#file-locks) |
| Events | poll, ppoll, select, pselect6, epoll_create(1), epoll_ctl, epoll_wait, epoll_pwait, epoll_pwait2, eventfd, eventfd2 (EFD_SEMAPHORE, EFD_NONBLOCK, EFD_CLOEXEC), timerfd_create/settime/gettime (TFD_TIMER_ABSTIME), memfd_create | done; an epoll interest belongs to the open file and goes away with its last release (Linux `eventpoll_release`); nesting loops and more than 4 levels give `ELOOP`; EPOLLET reports a ready file again only after new I/O (a global I/O sequence, so an unrelated event can repeat an edge); EPOLLONESHOT. All waiters still share one I/O wait queue (REV-6) |
| io_uring | io_uring_setup, io_uring_enter (GETEVENTS, EXT_ARG), io_uring_register (PROBE); ops NOP, READ, WRITE, READV, WRITEV, FSYNC, POLL_ADD, POLL_REMOVE, TIMEOUT, ACCEPT, CONNECT, CLOSE, SEND, RECV | done ([io_uring](#io_uring)); no SQPOLL, IOPOLL, links, fixed files or buffers, multishot |
| Sockets | socket, socketpair, bind, listen, accept, accept4, connect, sendto, recvfrom, sendmsg, recvmsg, sendmmsg, recvmmsg (MSG_WAITFORONE), shutdown, getsockname, getpeername, setsockopt, getsockopt | AF_UNIX stream done; AF_INET `SOCK_STREAM` (TCP), `SOCK_DGRAM` (UDP), `SOCK_RAW` done ([Sockets](#sockets)); AF_NETLINK `NETLINK_ROUTE` and `NETLINK_GENERIC` (`nlctrl`, `nl80211` from the Linux driver shim) done, uevent sockets without a producer (COMPAT-2) ([Sockets](#sockets)) |
| Time | clock_gettime (MONOTONIC, REALTIME, BOOTTIME, *_RAW, *_COARSE, PROCESS/THREAD_CPUTIME_ID), clock_getres, clock_nanosleep (TIMER_ABSTIME), nanosleep, gettimeofday, time, clock_settime, settimeofday, adjtimex, clock_adjtime | done; nanosecond clocks, sleeps wake within about 0.3 ms; no vDSO. Setting the clock needs uid 0 (`EPERM` otherwise). adjtimex keeps the NTP fields (status, frequency, errors, time constant, TAI): `ADJ_SETOFFSET` and `clock_settime` step the clock, `ADJ_FREQUENCY` changes its rate (at most 500 ppm), `ADJ_TICK` the second length, `ADJ_OFFSET_SINGLESHOT` slews at 500 ppm. `ADJ_OFFSET` with `STA_PLL` runs Linux's NTP discipline (`kernel/time/ntp.c`): the offset becomes a phase that decays by `phase >> (SHIFT_PLL + time_constant)` each second, the PLL adds `offset * interval` to the frequency, and the FLL (`STA_FLL`, or intervals over 2048 s) adds `offset / interval` (`STA_MODE`); `ADJ_TIMECONST` adds 4 unless `STA_NANO`, and `maxerror` grows 500 µs a second until `STA_UNSYNC`. Corrections are computed in closed form from the last adjtimex call (`kernel/linux/time.c`), so reading the clock costs no per-tick work and loses no precision. A step clears the NTP state as Linux `ntp_clear` does. The CMOS clock is not written back |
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
on shared memory by physical address. A key hashes (Fibonacci hashing) to one of 256 buckets, each a FIFO list with its
own spinlock; requeue takes both bucket locks in address order. `FUTEX_WAKE_OP` changes the second word with a
`lock cmpxchg` loop on user memory and decodes its argument like Linux: 12-bit operand and comparison argument
sign-extended, an `OPARG_SHIFT` shift above 31 masked to 5 bits, an unknown operation or comparison `-ENOSYS`. `CLONE_THREAD` puts the thread in the caller's thread group: `getpid`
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

Lifetime (SMP-safe, see [scheduler.md](scheduler.md#thread-teardown)): a dying thread only marks itself dead and
switches away; the CPU that switched away hands it to the reaper, which frees its kernel stack and `linux_thread_t`.
A `linux_process_t` holds one reference for its zombie (dropped by `wait4`/`waitid` or an ignoring parent) and one per
thread not yet freed; the address space goes with the last freed thread, because only then has no CPU its page map
loaded. A multithreaded `execve` first kills the other threads and waits (killable) until the reaper has freed them; a
second `execve` meanwhile, or a pending fatal signal, gives `-EAGAIN` (Linux `de_thread`). `clone` fails with `-EINTR`
once the caller is being killed, and a `vfork` parent's wait is killable.

## Signals
Each process has 64 `sigaction` slots. Each thread has a mask and a pending set (the process has a shared pending set
too). A standard signal sent twice before delivery is delivered once; every real-time signal (`SIGRTMIN` and up) is
queued with its `siginfo` and `si_value` (`rt_sigqueueinfo`, `rt_tgsigqueueinfo`), at most 1024 per process; past that
a `kill` still sets the bit without data and a `sigqueue` gets `-EAGAIN`. Fault signals are dequeued first, then the
lowest number. A signal is dropped as ignored only if the target does not block it (the leader thread's mask for a
process signal); `sigtimedwait` keeps the old mask in `real_blocked`, so a blocked default-ignored SIGCHLD still reaches
it. A fault signal raised while blocked or ignored resets the handler to `SIG_DFL` and kills (Linux `force_sig`).
Timespecs saturate at `KTIME_MAX`, so `sleep infinity` sleeps. Signals go out on the way back to user mode, after a syscall or an exception. The kernel
builds an `rt_sigframe` (return address = `sa_restorer`, `siginfo_t`, `ucontext_t` with the FXSAVE state) on the user
stack or the alternate stack. A blocked syscall returns `-EINTR`. It is restarted when the handler has `SA_RESTART` and
the call returned `-ERESTARTSYS` on the syscall path (`frame->vector` holds the syscall number, Linux `orig_ax`;
`rt_sigreturn` sets it to -1, so a restored `-ERESTARTSYS` is never restarted). CPU faults in user mode become SIGSEGV (`SEGV_MAPERR`/`SEGV_ACCERR`), SIGBUS, SIGFPE,
SIGILL or SIGTRAP through `idt_set_exception_hook`.

## Memory
`address_space_t` keeps a sorted list of regions (start, end, protection, flags, backing vnode and offset). Pages are
mapped on first touch by `address_space_handle_fault`. File mappings read from the vnode on fault. `MAP_SHARED` file
mappings of mappable vnodes (memfd, `/dev/shm`, `/dev/fb0`) map the backing pages themselves, so writes show up in the
file. `MAP_SHARED` mappings of ext4, FAT and exFAT files map page cache pages; `munmap`, exit and `msync` pass the
CPU's dirty bits to the page cache, and `msync(MS_SYNC)`, `fsync` and `sync` write those pages to the disk
([filesystems.md](filesystems.md#durability-and-corrupt-disks)). A region holds a vnode reference, so a mapped file
stays alive after `close` and `unlink`. `brk` grows a dedicated heap region.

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

- `linux_wait_queue_t` is a doubly linked list of `linux_wait_entry_t` (add and remove are O(1)). An entry either
  wakes its thread or runs a callback (`wake`), and exclusive entries sit at the tail: `linux_wait_queue_wake(queue,
  events)` runs every non-exclusive entry and stops at the first exclusive one that woke (Linux wake-one). A thread
  sleeping on one queue uses the entry embedded in `linux_thread_t`; `linux_wait_queue_sleep` returns `WAIT_WOKEN`,
  `WAIT_INTERRUPTED` (a signal is pending) or `WAIT_TIMED_OUT`. Futexes, `wait4` and vfork use their own queues.
- **Per-object queues.** Every pollable object owns its queues and wakes them with the events that changed: pipes
  (readers and writers), AF_UNIX endpoints, AF_INET sockets (woken by a TCP notify hook in the network thread),
  eventfd, timerfd (a kernel timer event), epoll instances, evdev devices, DRM clients, ALSA PCM streams and the ALSA
  timer. A write to one pipe wakes only that pipe's readers. Interrupt handlers and timer callbacks cannot take the
  kernel lock, so they call `linux_wait_queue_wake_deferred`: the queue goes on a spinlock-protected list that the
  services thread drains (`KERNEL_SERVICE_IO_NOTIFY`); an object whose queue may be on that list calls
  `linux_wait_queue_destroy` before it is freed. There is no signalfd yet.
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
  limited to 4 levels and loops give `ELOOP`.

**Unifying with platform wait queues.** The platform `wait_queue_t` (`kernel/sched/sched.h`, see
[drivers/platform.md](drivers/platform.md)) checks a condition under its own spinlock and cannot time out or be
interrupted. `wait.c` needs no lock of its own today because every caller holds the kernel lock. When it gains a deadline and a "signal pending" check, `linux_wait_queue_t` can become a thin wrapper:
`linux_wait_queue_sleep` would call `wait_queue_wait` with a condition that reads `entry->woken` or the pending signal
mask.

## io_uring
Code: `kernel/linux/io_uring.c` (Linux `io_uring/`), structures and flags from the UAPI `io_uring.h` in `io_uring_uapi.h`.
- **Rings.** `io_uring_setup` rounds the SQ size up to a power of two (at most 32768, `IORING_SETUP_CLAMP` clamps), the
  CQ is twice that unless `IORING_SETUP_CQSIZE`. The SQ and CQ rings share one block of physically contiguous pages
  (`IORING_FEAT_SINGLE_MMAP`: `IORING_OFF_SQ_RING` and `IORING_OFF_CQ_RING` map the same memory, laid out like Linux
  `struct io_rings`, the SQ index array after the CQEs); the SQE array is a second block at `IORING_OFF_SQES`. Both
  sit behind one vnode whose `mmap_redirect` and `page` hooks serve the mappings, so the memory lives until the ring
  file and the last mapping are gone. `IORING_SETUP_NO_SQARRAY`, `SUBMIT_ALL`, `COOP_TASKRUN`, `TASKRUN_FLAG`,
  `SINGLE_ISSUER` and `DEFER_TASKRUN` are accepted; SQPOLL, IOPOLL and the other flags give `EINVAL`, so the kernel never
  polls a ring.
- **Submission.** `io_uring_enter` copies each SQE once. Field checks follow the Linux `*_prep` functions; a bad SQE
  posts its error CQE and ends the batch unless `IORING_SETUP_SUBMIT_ALL`, a bad descriptor fails only its request.
  I/O operations run the same code as the syscalls (`linux_syscall_invoke`: read/pread64, readv/preadv, sendto,
  recvfrom, accept4, connect, fsync); an offset of -1 or a pipe or socket uses the file position
  (`IORING_FEAT_RW_CUR_POS`), send adds `MSG_NOSIGNAL`. The request holds a reference on its file.
- **Waiting without polling** (Linux fast poll). An operation whose file is ready runs once with `call_nonblocking`.
  When it would block (`-EAGAIN`, or a connect in progress) the request hooks an entry onto every wait queue the file's
  `poll` registers, like epoll. The hook's wake-up puts the request on the ring's ready list in O(1), sets
  `IORING_SQ_TASKRUN` and wakes `io_uring_enter` sleepers; the request runs again in the next `io_uring_enter` of the
  ring's process, as with `IORING_SETUP_DEFER_TASKRUN` (liburing enters the kernel when it sees `IORING_SQ_TASKRUN`).
  A file that registers no queue (a regular file, a device without `poll`) runs the operation blocking. `RWF_NOWAIT` and
  `MSG_DONTWAIT` complete with `-EAGAIN` instead of waiting. A request whose descriptor was closed or replaced before
  its retry completes with `-EBADF`.
- **Poll and timeouts.** `POLL_ADD` is one-shot and completes with the ready mask; pending polls sit in an AVL tree by
  `user_data`, so `POLL_REMOVE` is O(log n) (`-ECANCELED` for the poll, `-ENOENT` when none matches). `TIMEOUT` arms a
  kernel timer whose interrupt-context expiry goes through `linux_wait_queue_wake_deferred` to the request's hook and
  completes with `-ETIME`; with `off` > 0 it completes with 0 once that many other CQEs were posted (an AVL tree by
  target, so each CQE checks only the smallest). Timeouts round to the 10 ms tick.
- **Completions.** A full CQ ring keeps CQEs on an overflow list (`IORING_FEAT_NODROP`, `IORING_SQ_CQ_OVERFLOW`) that
  `io_uring_enter` flushes in order; beyond 4096 waiting CQEs one is dropped and counted in `cq.overflow`, as when Linux
  cannot allocate one. `io_uring_enter` with `IORING_ENTER_GETEVENTS` sleeps on the ring's wait queue until
  `min_complete` CQEs are ready, a signal (`EINTR`) or the `EXT_ARG` timeout (`ETIME`), with the optional sigmask
  applied like `ppoll`. The ring file polls readable while CQEs or woken requests wait, writable while the SQ has room.
- **Limits.** Only the process that created a ring may enter it (`EEXIST` otherwise, like `IORING_SETUP_SINGLE_ISSUER`;
  Linux also lets a forked child use it). No linked requests, drain, fixed files or buffers, buffer selection,
  multishot, cancel or eventfd registration; `IORING_REGISTER_PROBE` is the only register opcode. A ring cannot wait on
  its own descriptor (`EBADF`): its requests would keep its file alive.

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
| AF_NETLINK `SOCK_RAW`/`SOCK_DGRAM` | `kernel/linux/netlink_socket.c`. `NETLINK_ROUTE`: `RTM_GETLINK` (dump or one by index/`IFLA_IFNAME`), `RTM_GETADDR` and `RTM_GETROUTE` dumps with Linux attributes (`IFLA_STATS64`, `IFA_CACHEINFO`, routes in table 254, host routes as `RTN_LOCAL` in table 255), packed into 3776-byte datagrams ending in `NLMSG_DONE`; `RTM_NEWLINK` (group 1) and `RTM_NEWADDR`/`RTM_DELADDR` (group 5) notifications; requests `RTM_NEWADDR`/`RTM_DELADDR` (`EEXIST`, `EADDRNOTAVAIL`, `EBUSY` for a second IPv4 address on an interface), `RTM_NEWROUTE`/`RTM_DELROUTE` in the main table (`NLM_F_CREATE`/`EXCL`/`REPLACE` as `fib_table_insert`, `ESRCH` for a missing route), `RTM_NEWLINK` for `IFF_UP` and `IFLA_MTU` (creating links is `EOPNOTSUPP`), all `EPERM` without uid 0; `RTM_DELLINK` notifications when an interface goes; other types `EOPNOTSUPP`. `NLM_F_ACK` and error replies as `netlink_ack` (request echoed unless `NETLINK_CAP_ACK`). Port ids hashed per protocol, autobind to the tgid then negative ids; user-to-user unicast and multicast (root). `NETLINK_ADD/DROP_MEMBERSHIP`, `PKTINFO`, `NO_ENOBUFS`, `LIST_MEMBERSHIPS`, `CAP_ACK`, `EXT_ACK`, `GET_STRICT_CHK`; a full receive buffer drops the datagram and the next `recv` gives `ENOBUFS`. `NETLINK_KOBJECT_UEVENT` binds but has no producer yet; `NETLINK_GENERIC` (`kernel/linux/generic_netlink.c`): `nlctrl` (id 16, group `notify`) answers `CTRL_CMD_GETFAMILY` by name or id and dumps every family with its operations and multicast groups, as `ctrl_fill_info`; families get ids from 19 and multicast groups from a bitmap. The Linux driver shim registers `nl80211` and `MAC80211_HWSIM`; their `doit` and `dumpit` run in the shim, dumps continue as the reader drains its socket, and a closed socket sends `NETLINK_URELEASE` to them. `socketpair` gives `EOPNOTSUPP` |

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
