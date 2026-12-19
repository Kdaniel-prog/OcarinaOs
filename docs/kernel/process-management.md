# Process management: accounting, `/proc`, job control, terminals, namespaces, limits

Linux personality, `kernel/compatibility/linux`. Tickets: PROC-2, PROC-3, PROC-5, SEC-12 (partly). The syscall list is in
[linux-abi.md](linux-abi.md); credentials and ptrace-style access checks in [kernel-hardening.md](kernel-hardening.md).

## Accounting (`accounting.c`)

- Every thread keeps user and system nanoseconds, minor and major faults and voluntary and involuntary switches.
  The scheduler's per-thread runtime is split at each user ↔ kernel transition (`accounting_kernel_enter`,
  `accounting_user_return`), so user + system always equals the CPU time the scheduler charged.
- A thread that is reaped moves its counters into `exited_threads` of its process; a reaped child adds its totals
  (and its own children's) to the parent's `children` totals. `getrusage` (`RUSAGE_SELF`, `CHILDREN`, `THREAD`),
  `times`, `wait4` rusage and `/proc/<pid>/stat` read the same totals.
- Peak RSS is the high-water mark sampled when a space is detached (`execve`, exit) and at read time; it is an
  approximation (a short peak between two samples is missed). Major faults count swap-ins only; a page-cache miss is
  not reported to the fault path.
- `RLIMIT_CPU` ([Limits](#resource-limits)) reads the same totals through `accounting_cpu_limit_state`.

## `/proc/<pid>` (`process_filesystem.c`, `process_information.c`, `system_statistics.c`)

- `/proc` is the boot ramfs directory with wrapped operations; one dynamic node per pid is created at lookup and every
  read looks the process up again by pid, so a node never keeps a process alive (a reaped process gives `ESRCH`).
- Files: `stat`, `statm`, `status`, `cmdline`, `environ`, `comm`, `limits`, `maps`, `oom_score`, `oom_score_adj`,
  `cgroup`, links `exe`, `cwd`, `root`, directories `fd`, `fdinfo`, `task/<tid>/…`, `ns/`; `/proc/self`,
  `/proc/thread-self`, `/proc/stat`, `/proc/uptime`.
- Access follows ptrace's read mode (SEC-8): same real and effective IDs and no extra privilege, or `CAP_SYS_PTRACE`;
  `environ`, `maps`, `exe`, `cwd`, `root`, `fd` and `ns/*` fail with `EACCES` otherwise. `status`, `stat` and
  `cmdline` stay world readable like Linux.
- Not done: `/proc/loadavg` and the load averages of `sysinfo` (they need a periodic sample of the run queue, which
  the tickless scheduler does not have), `smaps`, `io`, `wchan`, `schedstat`, `mountinfo`.

## Signals and job control (`signal.c`)

- Group stop: `SIGSTOP`, `SIGTSTP`, `SIGTTIN` and `SIGTTOU` (unless caught or ignored) stop every thread of the
  process. The state lives in `linux_process_t` (`stopped`, `stop_signal`, `stop_unreported`, `continue_unreported`)
  and changes under the process lock ([scheduler.md](scheduler.md#process-lock)). `SIGCONT` continues at
  send time (Linux), even when blocked or ignored; stopping signals drop a pending `SIGCONT` and the other way round.
- `wait4` and `waitid` report `WUNTRACED` (stopped) and `WCONTINUED` (continued) children; the parent gets `SIGCHLD`
  with `CLD_STOPPED` / `CLD_CONTINUED` unless it uses `SA_NOCLDSTOP`.
- A child that exits while its parent ignores `SIGCHLD` or set `SA_NOCLDWAIT` is reaped by its own exiting thread:
  it is marked `reap_pending` under the process lock, so `wait4` skips it and fails with `ECHILD` once no other child
  is left, and it is released after the lock is dropped.
- `wait4` and `waitid` run without the kernel lock. The search, the report (PID, status, UID, stop signal, resource
  usage) and its consumption share one hold of the process lock: a collected zombie is claimed with `reap_pending`,
  so two threads waiting for any child never reap the same one, and it is released after the lock. A zombie is
  collectable only once its exit has notified the parent (`exit_notified`), so a wait never reaps a process whose
  last thread is still tearing it down; until then it counts as a live child.
- A sleeping call that a stop interrupts (`-EINTR` with a stop) is restarted after `SIGCONT` (`RESTART_AFTER_STOP`).
  `nanosleep` restarts with the full timeout instead of the remainder.
- An orphaned process group (no member's parent is in another group of the same session) that contains a stopped
  member gets `SIGHUP` then `SIGCONT` when it becomes orphaned (`signal_group_orphaned`).
- `pause` (34) is implemented. `alarm` and `setitimer` do not exist (COMPAT-3).

## Terminals, sessions and pseudoterminals (`terminal.c`, `pseudoterminal.c`)

- `terminal_t`: a line discipline shared by the pty slave and, later, other terminals. Input and output are 4096-byte
  rings. Canonical mode (`ICANON`, `ECHO*`, `ERASE`, `KILL`, `WERASE`, `LNEXT`, `EOF`, `EOL`), `ISIG`
  (`VINTR`, `VQUIT`, `VSUSP`), `ICRNL`, `INLCR`, `IGNCR`, `OPOST`/`ONLCR`, `VMIN`/`VTIME` in non-canonical mode.
  Terminators are a bitmap beside the ring; a `^D` EOF byte is flagged so a read of it returns 0.
- ioctls: `TCGETS`, `TCSETS`, `TCSETSW`, `TCSETSF`, `TIOCGWINSZ`, `TIOCSWINSZ` (sends `SIGWINCH` to the foreground
  group), `TIOCGPGRP`, `TIOCSPGRP`, `TIOCGSID`, `TIOCSCTTY`, `TIOCNOTTY`, `TIOCGPTN`, `TIOCSPTLCK`, `TIOCGPTLCK`,
  `TIOCINQ` (`FIONREAD`); `tcsetpgrp` is `TIOCSPGRP` with the Linux checks (`ENOTTY` for a terminal that is not the
  caller's, `EPERM` for a group of another session, `EINVAL`).
- Sessions: `setsid` drops the controlling terminal; a session leader without one acquires the first terminal it
  opens (unless `O_NOCTTY`), `TIOCSCTTY` takes one explicitly (`CAP_SYS_ADMIN` steals it). The terminal keeps the
  session and the foreground group; `linux_process_t.terminal` is a counted reference inherited at fork.
- Job control: a background group that reads gets `SIGTTIN`, one that writes (with `TOSTOP`) or changes termios gets
  `SIGTTOU`; an orphaned group gets `EIO` instead. A hangup (last master closed, or the session leader exits) sends
  `SIGHUP` and `SIGCONT` to the session and the foreground group; the scan of the process table is rare and linear.
- `/dev/ptmx` (5:2) opens a new pair; the slave is `/dev/pts/N` (136:N), mode 0620, owner = the opener's fsuid,
  group `tty` (5). `/dev/tty` (5:0) is the caller's controlling terminal. `/dev/pts` is a plain ramfs directory, not
  a separate devpts mount; slave nodes are removed when the master closes. At most 4096 pairs; indexes come from an
  `id_table`.
- Locking: each terminal has a sleeping lock (`terminal_t.lock`) for its rings, termios, window size, open counts,
  session and foreground group; reference counts are atomic. Reads and writes hold it and drop it only while they
  sleep; ioctls copy user memory before and after it; poll reads the ring indexes and open flags without it. A
  process's `terminal` pointer, session and group change under the process lock, which job-control checks, the hangup
  scan and the signals take inside the terminal lock. The pty files are `lock_free` and the `/dev/ptmx`, `/dev/pts/N`
  and `/dev/tty` nodes run under the VFS lock, which also guards the index table
  ([scheduler.md](scheduler.md#terminal-locks), `OCARINA-SCHED-TERMINAL-RACES`).
- Not done: `TIOCGPTPEER`, `TIOCPKT`, `IXON`/`IXOFF` flow control, `TCSBRK` drain, `TIOCOUTQ`, devpts mount options,
  and job control on the serial console (it stays a stub).

## Namespaces (`namespace.c`, `uts_namespace.c`, `ipc_namespace.c`)

- A `namespace_t` has a kind, an inode number, a reference count and a `namespace_operations_t` (`name`, `kind`,
  `clone_flag`, `initial_inode`, `create`, `destroy`). A `linux_process_t` holds one pointer per kind in
  `namespaces[]`; fork shares them, `clone` and `unshare` with the kind's flag create a new one first.
  A kind is added by registering its operations: that is where the cgroup namespace of CGROUP-2 plugs in
  (`name` "cgroup", `CLONE_NEWCGROUP`).
- `/proc/<pid>/ns/<name>` are magic links read as `uts:[N]`; opening one gives an nsfs file (regular file, inode
  `N`, symlink text `uts:[N]` in `/proc/self/fd`). The VFS has a `follow` operation for magic links (`vfs.h`).
  Two opens of the same namespace give the same inode, which is what `setns` and comparisons rely on.
- `setns(fd, flags)` (308): `fd` of an nsfs file; `flags` 0 or the matching clone flag (else `EINVAL`, `EBADF`),
  needs `CAP_SYS_ADMIN` (`EPERM`). `unshare(flags)` (272): the namespace flags and `CLONE_FILES` (copy of the
  descriptor table); other flags give `EINVAL`.
- UTS: `sethostname` (170) and `setdomainname` (171) (64-byte limit, `EINVAL` above, `CAP_SYS_ADMIN`), `uname` reads
  the process's UTS namespace.
- IPC: the kind exists (own inode, `unshare`, `setns`) but owns no resources until SysV IPC and POSIX message queues
  exist (COMPAT-3).
- Locking: reference counts are atomic; a process's `namespaces[]` pointers and the UTS names change under the process
  lock and old namespaces are released after it, so `uname`, `sethostname`, `setdomainname` and `setns` run without
  the kernel lock ([scheduler.md](scheduler.md#process-lock), `OCARINA-SCHED-UTS-RACES`).
- Deviation from Linux: namespaces belong to the whole process, not to a thread. `clone` with a namespace flag and
  `CLONE_THREAD` gives `EINVAL`.
- Blocked (SEC-12 stays 🟡): PID namespaces need `struct pid` and the PID allocator of PROC-6; mount namespaces need a
  per-process mount table (the table is global); user namespaces need uid/gid maps and capability scoping; network
  namespaces touch the whole stack. `/proc/sys/kernel/hostname` and `domainname` are not provided.

## Resource limits

`getrlimit`, `setrlimit` and `prlimit64` store per-process limits (Linux checks: soft ≤ hard, raising a hard limit
needs `CAP_SYS_RESOURCE`). They run without the kernel lock: the lookup, the permission check and the exchange share
one hold of the process lock, and the memory limits are copied into the address space under its exclusive lock
(for another process also under the kernel lock, because its `execve` replaces the space under it). Enforced:

| Limit | Behaviour |
|-------|-----------|
| `RLIMIT_NOFILE`, `STACK`, `AS`, `DATA`, `MEMLOCK` | see [memory.md](memory.md#limits) |
| `RLIMIT_NPROC` | threads per real user (`user_counts.c`, a hash table by uid). `fork` and `clone` fail with `EAGAIN` when the caller's user already has the limit; uid 0, `CAP_SYS_RESOURCE` and `CAP_SYS_ADMIN` are exempt. A `setuid` moves the thread to the new user and, when that exceeds the limit, `execve` fails with `EAGAIN` until it no longer does (Linux `PF_NPROC_EXCEEDED`). A thread releases its slot on exit before its parent can reap it. Deferred cleanup of the kernel stack does not delay a subsequent fork. |
| `RLIMIT_SIGPENDING` | queued signals per real user of the target process; `sigqueue` and other queued signals fail with `EAGAIN`; signals sent by `kill`, `tgkill` and the kernel are not refused (Linux `override_rlimit`) |
| `RLIMIT_CPU` | checked at every return to user mode against all threads' user + system time. At the soft limit the process gets `SIGXCPU` and the soft limit moves one second on (so it repeats each second); at the hard limit `SIGKILL`. |
| `RLIMIT_FSIZE` | regular files only: a write that starts at or past the limit gives `SIGXFSZ` and `EFBIG`; a write that crosses it is shortened; `truncate` and `ftruncate` past the limit give `SIGXFSZ` and `EFBIG` |
| `RLIMIT_NICE` | lowering a nice value to `n` needs `20 - n ≤` the limit or `CAP_SYS_NICE` (`EACCES`) |

Defaults: `NPROC` and `SIGPENDING` 32768 (Linux scales them with RAM), `NICE` and `RTPRIO` 0. Not done: `RLIMIT_RTPRIO`
(there is no `sched_setscheduler` yet, COMPAT-3), `RLIMIT_MSGQUEUE` (no message queues), `RLIMIT_RSS` (Linux ignores it too).

## Tests

`tools/test/linux_abi/process_abi_test.c` (`ACCOUNTING`, `PROC`, `JOBCONTROL`, `RLIMIT`), `terminal_abi_test.c` (`PTY`,
`TTY-SESSION`, `TTY-SIGNALS`, `TTY-SHELL`) and `namespace_abi_test.c` (`NAMESPACES`); all are listed in
`tools/test/smoke_test.sh` ([testing.md](../testing.md)).
