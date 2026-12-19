# Kernel security hardening

This page describes how the kernel protects itself from user programs: safe access to user memory, CPU protection bits,
users and capabilities, file permissions, and the related tests. Tickets: SEC-1 to SEC-9 in [backlog.md](../backlog.md).

## User memory (SEC-2)
Kernel code never dereferences a user pointer. Every read or write of user memory goes through the helpers in
`kernel/mm/virtual/user_memory.h`:

| Function | Returns |
|----------|---------|
| `copy_from_user(kernel_destination, user_source, length)` | 0, or `-EFAULT` |
| `copy_to_user(user_destination, kernel_source, length)` | 0, or `-EFAULT` |
| `clear_user(user_destination, length)` | 0, or `-EFAULT` |
| `copy_string_from_user(kernel_destination, user_source, capacity)` | string length; `capacity` when no NUL fits (the copy is then not terminated); or `-EFAULT` |
| `get_user(variable, user_address)`, `put_user(value, user_address)` | one object of the variable's size, same results as the copies |
| `user_compare_exchange_uint32(user_address, &expected, desired)` | `lock cmpxchg` on an aligned user word; `expected` receives the old value; 0, or `-EFAULT` (robust futexes) |
| `user_range_valid(address, length)` | 1 if the range is non-NULL and lies below `USER_SPACE_END`; touches nothing (Linux `access_ok`) |

The NT and Mach personalities use the same helpers (see [NT and Mach personalities](#nt-and-mach-personalities-sec-4)).
Linux syscall helpers built on top: `linux_copy_path_from_user` (`-EFAULT`, `-ENAMETOOLONG`, `-ENOENT` for an empty
path) and `linux_resolve_path(dirfd, user_path, out)` in `kernel/compatibility/linux/process/task.c`.

### How a fault becomes `-EFAULT`
1. `kernel/mm/virtual/user_memory.c` rejects ranges that wrap or reach `USER_SPACE_END` (`0x7FFFFFFFF000`, Linux's
   `TASK_SIZE_MAX`: the last canonical page is never user memory, so kernel and non-canonical addresses never reach the
   copy).
2. The copy itself runs in `kernel/arch/x86_64/user_copy.asm` (`rep movsb`, `rep stosb`, a byte loop for strings). Each
   instruction that may touch user memory has an entry in the `.exception_table` section: (faulting instruction,
   fixup address).
3. A page fault in kernel mode first goes to the Linux exception hook (`kernel/compatibility/linux/signal/signal.c`). For an address below
   `USER_SPACE_END` it runs the normal demand-paging and copy-on-write handler, so a helper can touch pages that are not
   mapped yet. The hook refuses instruction fetches (SMEP) and, with SMAP on, any access while `RFLAGS.AC` is clear,
   which means outside a helper.
4. If the hook cannot resolve the fault, `exception_dispatch` (`kernel/hal/cpu/interrupts/idt.c`) looks the faulting RIP up in the
   exception table (`kernel/hal/cpu/interrupts/exception_table.c`) and resumes at the fixup, which returns the bytes not copied. The
   C wrapper turns that into `-EFAULT`. A kernel fault with no table entry is a kernel bug and panics.

The table is sorted once at boot (insertion sort, four entries today) and searched with a binary search, so the lookup
stays O(log n) as helpers are added.

### Rules for syscall code
- Copy each user structure **once** into a kernel local, then validate and use the copy. Never read the same user
  memory twice: another thread on another CPU can change it in between (time-of-check to time-of-use).
- Arrays (iovecs, poll fds, `SCM_RIGHTS`, execve argv/envp, DRM handle lists) are copied into kernel memory once,
  on the stack when small, otherwise on the heap with a fixed bound, and freed on every path.
- Results are built in a kernel local and copied out once. Follow Linux's order: most calls do the work first and
  report `-EFAULT` when the final copy-out fails (`wait4` reaps the child, `pipe2` closes both descriptors).
- File and device `read`/`write` operations only ever see kernel buffers. `read`, `write`, `readv`, `writev`,
  `pread64`, `pwrite64`, `preadv`, `pwritev` bounce through a buffer of up to 64 KiB (256 bytes or less on the
  stack). Regular files and block devices loop over chunks; pipes, sockets and character devices take one chunk, where
  a short count is legal. A fault after some bytes moved returns the bytes so far, as Linux does.
- `ioctl` arguments stay raw user addresses: every ioctl handler uses the helpers. The DRM layer copies the ioctl
  structure in and out around the handler, like Linux `drm_ioctl`.
- `execve` copies argv and envp into one kernel buffer before the old image is torn down, so a bad pointer returns
  `-EFAULT` to the caller instead of killing it.
- iovec arrays are limited to 1024 entries (`IOV_MAX`; `readv` family `EINVAL`, `sendmsg`/`recvmsg` `EMSGSIZE`) and the
  length sum is capped at `MAX_RW_COUNT`, so it cannot overflow. A control message whose `cmsg_len` runs past
  `msg_controllen` is `EINVAL`, and every `SCM_RIGHTS` descriptor is checked before any is queued (REV-2).
- Writes the kernel makes on its own behalf (`clear_child_tid`, robust futex words at exit and exec) ignore a fault:
  the field is cleared first, so a bad address is never written twice (REV-1).

## Register state and address limits (SEC-1)
User input must never make the kernel fault. The cases and what Linux does, which the kernel copies:

| Input | Result |
|-------|--------|
| A return to user mode with RIP at or above `USER_SPACE_END` (`rt_sigreturn`, a signal handler address), or wrong CS/SS | `linux_return_to_user` checks `user_register_state_valid()` last and forces SIGSEGV instead of running `iretq`, which would fault in ring 0 after `swapgs`. Linux reaches the same SIGSEGV through its bad-IRET fixup |
| `CLONE_SETTLS` or `arch_prctl(ARCH_SET_FS)` with a TLS base at or above `USER_SPACE_END` | `-EPERM` (Linux `do_arch_prctl_64`), so `wrmsr` never sees a non-canonical value |
| ELF entry point (the interpreter's when there is one) at or above `USER_SPACE_END` | `-EINVAL` (Linux `BAD_ADDR`). Linux reports it after the point of no return and the process dies with SIGSEGV; OcarinaOs checks before the old image is dropped, so `execve` returns the error |
| `MAP_FIXED` below `USER_MMAP_MINIMUM_ADDRESS` (64 KiB, Linux `vm.mmap_min_addr`) | `-EPERM`; a hint below it is ignored. Page 0 stays unmapped, so a kernel NULL dereference can never reach user data. Linux lets `CAP_SYS_RAWIO` map lower; there are no capabilities yet (SEC-8) |
| `MAP_FIXED` reaching past `USER_SPACE_END` | `-ENOMEM` |
| `clone` flags OcarinaOs does not implement (namespaces, `CLONE_PIDFD`, `CLONE_NEWTIME`, `CLONE_CLEAR_SIGHAND`, `CLONE_INTO_CGROUP`) | `-EINVAL`, what a Linux kernel built without those features returns. `clone3` also rejects a signal or `CLONE_DETACHED` in `flags` |

`signal_force` follows Linux `force_sig_info`: a forced signal that is blocked or ignored gets the default action, so
a SIGSEGV raised while the SIGSEGV handler runs, or a handler address that is itself bad, ends the process instead of
looping. The NT and Mach personalities have no signals: `syscall_handle` runs the same check after their calls and
ends the process instead (`process_exit_current`, status 139).

## NT and Mach personalities (SEC-4)
The NT personality only runs small PE tools (Windows games use Wine on the Linux ABI, see
[architecture.md](../architecture.md)), so it stays small; what exists follows these rules:
- **Every pointer goes through the helpers.** `NtWriteFile`, `NtReadFile` and BSD `write` check the whole range with
  `user_range_valid` first, so a kernel address fails before any byte moves: `STATUS_ACCESS_VIOLATION`, or `EFAULT`
  for BSD. `NtCreateFile` closes the new handle again when it cannot store it.
- **Per-process handle tables** (`kernel/compatibility/windows/handle.c`): a growable array with a free list, O(1) insert, lookup and
  close, amortized O(1) growth by doubling. Handle values are `(slot + 1) * 4`, as in NT; the table is allocated on
  the first open and capped at 4096 handles. An entry holds an `open_file_t`, the same open file description as Linux,
  and `NtCreateFile` opens regular files only (devices and pipes block on Linux wait queues).
- **One process teardown** (`process_release` in `kernel/sched/process.c`) for every personality: the personality's
  release hook (NT: close every handle), then `vmm_release_user_pagemap` frees every page the page map owns
  (`VMM_OWNED_PAGE`), the page tables and the PML4, then the PCB. Linux reaches it from `process_put` after its own
  address space is gone; kernel, NT and Mach processes when the reaper frees their last thread.
- **Exit**: NT and Mach processes are single-threaded. `NtTerminateProcess`, BSD `exit`, a user-mode CPU exception
  and a bad register state on syscall return all end in `process_exit_current`, which logs
  `[PROC] pid N exited with status S`; the reaper then releases the process.
- **Unknown calls fail.** An unknown NT service returns `STATUS_INVALID_SYSTEM_SERVICE` (Windows `KiSystemService`).
  An unknown BSD call returns `ENOSYS`; an unknown Mach trap returns `KERN_INVALID_ARGUMENT`, the result of XNU's
  `kern_invalid` (XNU on x86-64 raises `EXC_SYSCALL` instead, but there are no exception ports). BSD errors use the
  XNU convention: positive errno in RAX with the carry flag set. `mach_msg` returns `MACH_SEND_INVALID_DEST`, since
  there are no ports.
- **Loaders**: every PE section and Mach-O segment must lie inside user space, load commands and the section table
  must lie inside the file, and the entry point must be a user address, so an image can never map pages into the
  kernel half of its page map.

### Locking
NT and Mach calls run without the kernel lock (KLOCK-1 stage 11a, [scheduler.md](scheduler.md#removing-the-kernel-lock-klock-1)),
on every CPU at once. They own no shared state of their own, so they need no new lock:
- **Per-process state**: the handle table, the PID and the thread are touched only by the process's one thread, and
  the release hook runs after that thread is gone (the reaper). Nothing shares a handle table: there is no
  `NtDuplicateObject` and no handle inheritance yet.
- **No named objects**: there is no object directory, section, event, mutex or Mach port yet. Each one gets its own
  lock when it is added (a spinlock for a name table without sleeping, a `sleep_lock_t` when it may sleep).
- **Shared state reached through other subsystems** keeps those locks: `NtCreateFile` walks the path and opens the
  file under the VFS lock; `NtReadFile` reads a ramfs file under the VFS lock and takes the kernel lock itself only
  for a file whose operations are not `lock_free` (a disk filesystem, filesystems.md "Locking"); the last reference
  of an open file is dropped under the kernel lock (`open_file_release`, scheduler.md "Files without the kernel
  lock"). The console has the serial ring's spinlock and the screen's sleep lock.
- **Exit** (`process_exit_current`) marks the thread dead and switches away; it never needed the kernel lock. A bad
  register state on return (SEC-1) still ends the process there.

`OCARINA-NT-RACES-OK` checks it on 4 CPUs: both `wintest` processes open their image file, read 8 bytes and close it 2000
times at once, check every read against the mapped image, and check that each open reuses the same free slot.

## Kernel page tables (SEC-3)
- **Limine base revision 3** (`kernel/hal/platform/limine/limine_requests.c`; `kmain` stops if the bootloader does not honour it):
  no lower-half identity map, and the HHDM covers only usable RAM, bootloader-reclaimable memory, the kernel and
  modules, and framebuffers. Firmware tables are mapped on demand with `vmm_map_firmware_memory` (read-only, NX); ACPI
  uses it for the RSDP (a physical address in revision 3) and every table.
- `vmm_init` copies only the higher half of Limine's PML4 into the kernel page map, sets NX on every higher-half PML4
  entry except the kernel image's, and clears the user bit Limine puts on its higher-half tables. New higher-half
  tables never get the user bit (`table_flags_for`), and every PTE address is masked with `VMM_ADDRESS_MASK`.
- MMIO from `vmm_map_mmio` is NX and uncacheable (PCD + PWT select PAT entry 3, UC in Limine's PAT layout);
  `vmm_map_mmio_write_combining` is NX and uses PAT entry 5 (WC). Both live in their own window ([memory.md](memory.md#dma-buffers-and-device-memory)).
- UEFI runtime services are called with physical pointers (no `SetVirtualAddressMap` yet), so `firmware_enter_setup`
  switches to a throwaway page map with the kernel half plus a 2 MiB-page identity map of the first 4 GiB and every
  memory-map region (`vmm_new_identity_pagemap`). BOOT-3 replaces this with a proper EFI page map.
- **Self-test** `vmm_check_kernel_mappings` (end of `kmain`) walks the kernel page map: no lower-half entry, no user
  bit and no writable + executable leaf anywhere in the kernel half. It prints `OCARINA-WX-OK` or one line per
  violation. There are no documented exceptions today: Limine maps the kernel text R-X, rodata R and data RW-NX.

## Random numbers (SEC-5)
`kernel/lib/crypto/random.c` follows the design of Linux `drivers/char/random.c` (5.17+):
- **Input pool**: a BLAKE2s-256 hash (`kernel/lib/crypto/primitives/blake2s.c`, RFC 7693) that absorbs every input with a credited
  number of entropy bits. Sources: RDSEED (or RDRAND) at boot and at every reseed, 256 bits credited when the CPU
  gives four 64-bit words; every device interrupt (`interrupt_dispatch` mixes the cycle counter and vector into a
  per-CPU fast pool with one SipHash round and credits 1 bit per 64 interrupts); hardware RNGs (virtio-rng through
  the Linux driver shim, full credit like Linux hwrng quality 1000); timer jitter while a reader waits; writes to
  `/dev/random` or `/dev/urandom` (no credit).
- **Generator**: a ChaCha20 key (`kernel/lib/crypto/primitives/chacha20.c`, RFC 8439). Once 256 bits are credited the key is derived
  as BLAKE2s(old key, pool digest) and the generator counts as seeded (`[RANDOM] generator seeded with 256 bits of
  entropy`); after that it reseeds at most once a minute when used. Every request takes one ChaCha20 block: the first
  32 bytes replace the key (fast key erasure, so earlier output cannot be recovered from a later key), the other 32
  key the request's own stream. Cost: one block per 64 output bytes; idle cost is zero (no thread, no timer).
- **API**: `random_bytes()`, `random_u64()`, `random_is_seeded()`, `random_add_entropy()`. The Linux shim's
  `get_random_*` use it too.
- **User interface** (Linux semantics): `getrandom` blocks until seeded (each wait collects 1 ms of timer jitter and
  can be interrupted by a signal), `GRND_NONBLOCK` returns `EAGAIN` before seeding, `GRND_INSECURE` never waits,
  `GRND_RANDOM | GRND_INSECURE` is `EINVAL`. `/dev/urandom` (1:9) never blocks, `/dev/random` (1:8) waits until
  seeded, as on Linux 5.18+. `AT_RANDOM` (glibc's stack canary and pointer guard) comes from `random_bytes`.
- **Self-test**: `OCARINA-RANDOM-KAT-OK` at boot checks the RFC 8439 section 2.3.2 ChaCha20 block and the RFC 7693
  BLAKE2s-256 digest of "abc".

## Address-space layout randomization (SEC-6)
Each `execve` randomizes the PIE base, the mmap area and dynamic loader, the stack (pages plus a sub-page gap) and the
brk start, with Linux's entropy. The table and the `ADDR_NO_RANDOMIZE` opt-out are in
[linux-abi.md](linux-abi.md#memory). Static non-PIE programs keep their code at the link address, as on Linux.

## Kernel stacks (SEC-7)
- **Guard pages**: every thread's 16 KiB kernel stack comes from `kernel/mm/virtual/kernel_stack.c`, a range of its own at
  `0xFFFFFE0000000000` (PML4 entry 508, reserved before the first page map copies the kernel half). Each 32 KiB slot is
  16 KiB of unmapped guard pages below 16 KiB of stack, built from single pages (no contiguous allocation). The FXSAVE
  area moved from the bottom of the stack into `thread_t`. Stack addresses are not in the HHDM, so `virt_to_phys` on a
  stack buffer is wrong; DMA uses `dma.c` buffers. Freed slots wait in a 32-entry quarantine, and one
  `tlb_shootdown_kernel` makes them reusable, so no CPU keeps a stale entry for a slot's new pages. The bootstrap
  CPU's boot stack and the application processors' start stacks stay in the HHDM: Limine's page tables, live when an AP
  starts, do not map the stack range.
- **IST stacks**: #DF, NMI and #MC switch to per-CPU stacks of their own (IST 1-3, guarded slots too), so they work
  when RSP is in a guard page or, for NMI and #MC, still a user value. A kernel #PF in a guard page, or the #DF it
  becomes when RSP itself is there (CR2 keeps the address), prints `[EXCEPTION] kernel stack overflow  cr2=…` and
  panics instead of triple-faulting. NMI, #DF and #MC are fatal: they never take the kernel lock (B49), never run the
  personality hook and panic ([crash-capture.md](crash-capture.md#panic)); an NMI sent to stop the CPUs for a panic
  or kexec parks its CPU instead.
- **Stack protector**: the kernel and the Linux shim build with `-fstack-protector-strong
  -mstack-protector-guard=global`. `kernel/core/panic/stack_protector.c` seeds `__stack_chk_guard` from the random generator
  in `kmain` (marked `no_stack_protector`, it is the only function live at that moment) before any other thread
  exists; `__stack_chk_fail` prints `[EXCEPTION] stack protector: kernel stack corrupted, return address …` and panics.
  The ticket asked for a per-CPU canary; one global value is used because threads migrate between CPUs in the middle
  of a function, and a per-thread canary at `%gs:` (Linux's way) would be wrong in early boot and in NMIs before
  `swapgs`.
- **Zeroed locals**: `-ftrivial-auto-var-init=zero` zeroes every automatic variable, so no stale stack data leaks to
  user space through padding or a short copy. GCC emits `memset` calls for large locals; `kernel/lib/memory.c` has
  the one `memset` (`rep stosb`) shared by the kernel and the Linux shim.

## CPU protection bits
`cpu_enable_features` (`kernel/hal/cpu/cpu.c`) sets, on every CPU, whatever CPUID leaf 7 reports:
- **SMEP** (CR4 bit 20): the kernel faults instead of executing a user page.
- **SMAP** (CR4 bit 21): the kernel faults on any user page unless `RFLAGS.AC` is set. Only the helpers in
  `user_copy.asm` set it (`stac` ... `clac`). Interrupt and exception entries run `clac`, and `SYSCALL` clears AC through
  `MSR_FMASK`, so no handler inherits an open window from user mode or from an interrupted helper. On CPUs without
  SMAP, `stac`/`clac` would raise `#UD`, so they run only when `user_access_smap_enabled` is set.
- **UMIP** (CR4 bit 11): `sgdt`, `sidt`, `sldt`, `smsw` and `str` fault in user mode, so user programs cannot read
  kernel table addresses. Like Linux 5.4+ (`arch/x86/kernel/umip.c`), `kernel/compatibility/linux/system/umip.c` emulates `sgdt`, `sidt`
  and `smsw` for the faulting process: the table bases read `0xFFFFFFFFFFFE0000` (GDT) and `0xFFFFFFFFFFFF0000`
  (IDT) with limit 0, and `smsw` reads `0x80050033`. 64-bit Windows games under Wine execute these instructions and
  would crash otherwise. `sldt` and `str` are not emulated and raise SIGSEGV, as on Linux. The decoder handles
  prefixes, REX, ModRM, SIB, RIP-relative and FS/GS-relative operands. (The SEC-3 ticket asked for SIGSEGV on `sidt`;
  Linux's behaviour wins.)
- **CR0.WP**: the kernel honours read-only pages, so a kernel write to a copy-on-write page takes the fault and copies.

The bootstrap CPU prints what it enabled, for example `[CPU] SMEP SMAP UMIP on`, or
`[CPU] no SMEP, SMAP or UMIP on this CPU`.

## Credentials (SEC-8)
`kernel/compatibility/linux/process/credentials/credentials.c` follows Linux `struct cred`: real, effective, saved and filesystem UID and GID, the
supplementary groups (sorted with heap sort, searched with binary search, shared by reference count), the five
capability sets (inheritable, permitted, effective, bounding, ambient; capabilities 0 to 40 like Linux 6.x) and the
securebits. Credentials belong to a thread (`linux_thread_t.credentials`, Linux `task->cred`), are shared with
reference counts, and never change once installed: a change copies them, edits the copy and installs it
(`credentials_copy` + `linux_credentials_commit`, Linux `prepare_creds`/`commit_creds`). glibc applies `set*id` to all
threads with its `SIGSETXID` broadcast, as on Linux. init starts as root with every capability, and children inherit
their creator's credentials.

- **IDs** (`kernel/compatibility/linux/process/credentials/credential_syscalls.c`, Linux `kernel/sys.c`): `setuid`, `setgid`, `setreuid`, `setregid`,
  `setresuid`, `setresgid`, `setfsuid`, `setfsgid`, `setgroups`/`getgroups` with Linux's rules: without `CAP_SETUID`
  (`CAP_SETGID`) a process may only pick one of its current real, effective or saved IDs; `-1` keeps an ID;
  `setuid(-1)` is `EINVAL`; `setfsuid` returns the old value either way; `setgroups` needs `CAP_SETGID` (`EPERM`) and at
  most 65536 groups (`EINVAL`). Capabilities follow the UIDs like Linux `cap_emulate_setxuid`: leaving every root UID
  clears permitted and effective (permitted stays with `PR_SET_KEEPCAPS`) and ambient; leaving effective UID 0 clears
  effective; returning to it restores effective from permitted; `setfsuid` drops or restores the filesystem
  capabilities. `SECBIT_NO_SETUID_FIXUP` turns this off.
- **Capabilities:** `capget`/`capset` (versions 1, 2, 3; an unknown version gets version 3 written back and `EINVAL`,
  a `NULL` data pointer probes), with `cap_capset`'s rules (no new permitted bits, effective within permitted,
  inheritable within inheritable|permitted unless `CAP_SETPCAP`, and within the bounding set). `prctl`:
  `PR_CAPBSET_READ`/`DROP`, `PR_CAP_AMBIENT` (`IS_SET`, `RAISE`, `LOWER`, `CLEAR_ALL`), `PR_GET`/`SET_KEEPCAPS`,
  `PR_GET`/`SET_SECUREBITS` (with the lock bits), `PR_GET`/`SET_NO_NEW_PRIVS` (per thread, inherited, never cleared).
- **execve** (Linux `bprm_fill_uid` + `cap_bprm_creds_from_file`; files have no capability attributes): a set-user-ID
  file sets the effective UID to its owner, a set-group-ID file with group execute the effective GID, both ignored
  under `no_new_privs`. Root (real or effective, unless `SECBIT_NOROOT`) gets bounding|inheritable as permitted, and
  effective root gets them as effective too; others keep only their ambient set. With `no_new_privs`, an exec that
  would change IDs or add capabilities falls back to the real IDs and the old permitted set. Saved and filesystem IDs
  follow the effective ones, a set-ID exec clears the ambient set and the personality flags of `PER_CLEAR_ON_SETID`
  (so `ADDR_NO_RANDOMIZE` cannot reach a set-user-ID program), `SECBIT_KEEP_CAPS` is cleared. The auxiliary vector
  carries `AT_UID`, `AT_EUID`, `AT_GID`, `AT_EGID` and `AT_SECURE` (set for a set-ID exec or a non-root exec that
  gains capabilities), which makes glibc ignore `LD_*` variables.
- **Permission checks:** `kill`, `tkill`, `tgkill`, `rt_sigqueueinfo` need the same real or saved UID as the target's
  real or saved UID (sender's real or effective), or `CAP_KILL`; `SIGCONT` within the session is always allowed
  (Linux `check_kill_permission`). `kill(pid)` reports `EPERM`, a process group succeeds if one member got the signal,
  `kill(-1)` counts refusals as sent. `setpgid` follows Linux (only the caller or its own child, `EACCES` once the
  child called `execve`, `EPERM` across sessions, for a session leader, or for a group that does not exist in the
  session). `prlimit64` on another process needs all its real, effective and saved IDs equal to the caller's real ones,
  or `CAP_SYS_RESOURCE`. `sched_setaffinity` and `setpriority` on another user's thread need `CAP_SYS_NICE` (`EPERM`),
  and lowering a nice value needs it too, or room in `RLIMIT_NICE` (`EACCES`). `/proc/<pid>/{environ,maps,exe,cwd,root,fd,fdinfo,ns/*}` need ptrace read access (same IDs, or `CAP_SYS_PTRACE`: `EACCES`). `RLIMIT_NPROC` does not bind uid 0, `CAP_SYS_RESOURCE` or `CAP_SYS_ADMIN`. `unshare`, `setns` and `clone` with a namespace flag, `sethostname` and `setdomainname` need `CAP_SYS_ADMIN` (`EPERM`) ([process-management.md](process-management.md)). Pty slaves are `0620` owned by the opener with group `tty` (5). `reboot` needs `CAP_SYS_BOOT`,
  `clock_settime`/`settimeofday`/`adjtimex` `CAP_SYS_TIME`, network interface changes and netlink multicast groups
  `CAP_NET_ADMIN`, DRM master without having been master before `CAP_SYS_ADMIN`.
- No user namespaces yet (SEC-12): every ID is a global kernel ID.

## File permissions (SEC-9)
The VFS asks a policy hook (`vfs_access_control_t` in `kernel/vfs/vfs.h`); the Linux personality installs
`kernel/compatibility/linux/file/access/file_permissions.c`. Kernel threads have no Linux thread and pass every check.
- **Checks (Linux `generic_permission`):** the owner, group or other bits by fsuid, fsgid and the supplementary groups;
  then `CAP_DAC_READ_SEARCH` (read files, read and search directories) and `CAP_DAC_OVERRIDE` (everything, but a file
  must have at least one execute bit to run). The path walk needs search (`x`) on every directory; `open` the access
  mode (plus write for `O_TRUNC`; a file the call created is not checked again); `execve` and the ELF interpreter `x`
  on a regular file; create, `mkdir`, `symlink` write and search on the parent after the `EEXIST` check; `unlink`,
  `rmdir` and `rename` delete permission on each directory involved plus the sticky rule (owner of the file or the
  directory, or `CAP_FOWNER`, else `EPERM`); moving a directory to another parent needs write on it; `chdir`/`fchdir`
  search; `truncate` write; `utimensat` owner, `CAP_FOWNER` or write.
- **Owner of new nodes (Linux `inode_init_owner`):** fsuid, and fsgid or the group of a set-group-ID parent (new
  directories inherit the bit; a group-executable set-group-ID file loses it outside the group without `CAP_FSETID`).
- **chmod/chown:** `chmod` needs the owner or `CAP_FOWNER` and drops set-group-ID outside the file's group without
  `CAP_FSETID`; `chown` needs `CAP_CHOWN`, except that the owner may set the group to one of its groups; on a
  non-directory it clears set-user-ID, and set-group-ID when group-executable or outside the group.
- **access/faccessat:** without `AT_EACCESS` the walk and the check run with the real IDs as filesystem IDs and, for
  non-root, no capabilities (Linux `access_override_creds`: the thread's credentials are swapped for the call).
- **Filesystems:** ramfs and ext4 keep mode and owner (`set_attributes` writes the ext4 inode); a node whose mode is 0
  carries `VNODE_FLAG_MODE_SET`. FAT, exFAT and NTFS have no owners: everything is root's, files `0755` (`0555`
  read-only or on NTFS), and `chmod`/`chown` give `EPERM`, like the Linux drivers with default mount options.
  AF_UNIX socket paths live in a kernel namespace, not in the filesystem, so `bind`/`connect` have no file checks.
- **Device nodes:** fixed group IDs (`kernel/vfs/pseudo_filesystems/ramfs/ramfs.h`): `audio` 29 and `video` 44 as in Debian, `input` 101,
  `render` 102. `/dev/input/event*` `0660 root:input`, `/dev/fb0` and `/dev/dri/card0` `0660 root:video`,
  `/dev/dri/renderD128` `0666 root:render`, `/dev/snd/*` `0660 root:audio`; `/dev/null`, `zero`, `random`, `urandom`
  stay `0666`. `/dev/shm` is `01777`; its objects belong to their creator with mode `0600`, and all of them together
  are bounded to half of RAM (the tmpfs default); charging them to their owner belongs to PROC-3.
- **Mappings:** device memory (framebuffer, `/dev/shm`) cannot be mapped `MAP_PRIVATE` writable (`EINVAL`), and a
  private device mapping or a shared mapping of a file opened without write access refuses a later
  `mprotect(PROT_WRITE)` with `EACCES` (Linux clears `VM_MAYWRITE`; `denied_protection` on the region).
- **Peer credentials:** `SO_PEERCRED` returns the peer's pid, euid and egid from `connect`/`socketpair` (a listening
  socket reports its owner, an unconnected one pid 0 and the overflow ID 65534). `SO_PASSCRED` makes `recvmsg` put
  `SCM_CREDENTIALS` first: the sender's explicit, checked credentials (own pid or `CAP_SYS_ADMIN`, a real, effective
  or saved ID or `CAP_SETUID`/`CAP_SETGID`, else `EPERM`) or its pid, real uid and real gid. A stream socket keeps the
  credentials of its last write, where Linux keeps them per message.

## Tests
- `OCARINA-ABI-CREDENTIALS-OK` (`tools/test/linux_abi/process_security_test.c`, step 6): forked children drop to uid 1000 and
  check that `setuid(0)`, `setreuid(-1, 0)`, `setresuid(0, -1, -1)`, `setgid(0)` and `setgroups` fail with `EPERM`,
  that root processes (init, the parent) cannot be signalled, that `setpriority`, `prlimit` and `sched_setaffinity`
  on the parent and a lower nice value fail, that `reboot` is `EPERM` and that capabilities are gone; supplementary
  groups read back sorted; a saved UID 0 lets `seteuid(0)` restore the effective capabilities; `PR_SET_KEEPCAPS` keeps
  permitted, `capset` raises `CAP_KILL` from it and cannot add new bits; `capget` version probing, `no_new_privs`,
  `PR_CAPBSET_DROP` (a root exec then lacks the dropped capability), and a set-user-ID root copy of the test run by
  uid 1000 (euid 0, saved 0, `AT_SECURE` 1, `AT_UID`/`AT_EUID`), which `no_new_privs` disables.
- `OCARINA-ABI-PERMISSIONS-OK` (same program, step 6): on `/tmp` (ramfs) and `/mnt/sda` (ext4) uid 1000 cannot read,
  delete, `chmod` or `chown` a root `0600` file, create in a root `0755` directory, write or truncate a `0644` file,
  run it, or enter a `0700` directory; in a sticky directory it creates a file it owns, cannot delete or replace
  root's file, and may `chmod` and `chgrp` its own; root cannot run a file without `x`; with real uid 1000 and euid 0
  `access` fails where `open` and `AT_EACCESS` succeed; `/dev/input/event0` is `0660 root:input` and closed to uid
  1000; a writable `MAP_PRIVATE` of `/dev/fb0` and `mprotect(PROT_WRITE)` on a read-only shared mapping fail;
  `SO_PEERCRED` after `socketpair` and `connect`, `SO_PASSCRED` and a forged `SCM_CREDENTIALS` (`EPERM`).
- `OCARINA-ABI-USER-MEMORY-OK` (`tools/test/linux_abi/linux_abi_test.c`, step 6): `read`, `uname`, `rt_sigprocmask`,
  `clock_gettime`, `write`, `sendmsg` (bad header and bad payload) and `execve` (bad path, and a bad argv string in a
  forked child that must survive) with unmapped, read-only, `PROT_NONE`, kernel, non-canonical and last-canonical-page
  pointers all return `EFAULT`; a write from a read-only page still works.
- `OCARINA-ABI-HARDENING-OK` (step 6): forked children `rt_sigreturn` to a non-canonical RIP and install a
  non-canonical signal handler; each must die from SIGSEGV. With UMIP, `sgdt`/`sidt`/`smsw` must return Linux's dummy
  values and `str` must raise SIGSEGV. The parent checks `EPERM` for a
  non-canonical TLS in `clone` and `arch_prctl`, `EINVAL` for `CLONE_NEWUSER`, `clone3` with `CLONE_NEWNS` and with a
  signal in `flags`, `EPERM` for `MAP_FIXED` at 0, `ENOMEM` for `MAP_FIXED` on the last canonical page, success at
  64 KiB, and that an ELF with a non-canonical entry point is rejected.
- `OCARINA-NT-SECURITY-OK` (step 2, printed by both of the two `wintest.exe` processes): a write from a kernel
  pointer, a read into one and an `NtCreateFile` that stores the handle at one fail with `STATUS_ACCESS_VIOLATION`;
  handle 4 is invalid before the first open even though the other process holds its own handle 4 open; the first open
  gets handle 4 and reads `MZ`; service 0xFFF returns `STATUS_INVALID_SYSTEM_SERVICE`. The handle stays open at exit.
  `OCARINA-MACH-SECURITY-OK` (`mactest`): a write from a kernel pointer gets `EFAULT` with the carry flag, BSD call 500
  `ENOSYS`, Mach trap -100 `KERN_INVALID_ARGUMENT`. `OCARINA-FOREIGN-TEARDOWN-OK`: after the last NT or Mach process
  is freed, no page and no heap byte is charged to `MEMORY_TAG_WINDOWS` or `MEMORY_TAG_MACOS`.
  `OCARINA-NT-RACES-OK` (step 4, 4 CPUs, from both processes): the race loop of [Locking](#locking).
- `OCARINA-WX-OK` (steps 2 and 3): the page-table self-test above. `OCARINA-RANDOM-KAT-OK` (step 2): the
  ChaCha20/BLAKE2s known-answer test.
- `OCARINA-ABI-RANDOM-OK` (step 6): 64 KiB from `/dev/urandom` pass a chi-square test (255 degrees of freedom, limit
  400), `/dev/random` and blocking and `GRND_NONBLOCK` `getrandom` return data, `GRND_RANDOM | GRND_INSECURE` fails
  with `EINVAL`, and an exec'd child sees different `AT_RANDOM` bytes. Step 6 boots with RDRAND/RDSEED and also
  greps `[RANDOM] generator seeded`.
- `OCARINA-ABI-ASLR-OK` (step 6): `tools/test/linux_abi/aslr_probe.c`, a dynamic PIE that uses the ISO's glibc, prints its
  executable, loader (`AT_BASE`), stack, `sbrk(0)` and mmap addresses. Two runs must differ in all five; two runs under
  `personality(ADDR_NO_RANDOMIZE)` must match.
- `OCARINA-ABI-EXIT-OK` (step 6): forked children exit with an unmapped `clear_child_tid` and from a thread with a
  read-only one and must exit normally; a child dies holding a process-shared robust mutex while the parent sleeps in
  `pthread_mutex_lock`, which must return `EOWNERDEAD`.
- `OCARINA-ABI-IOVEC-OK` (step 6): a second thread flips `iov_base` between a buffer and a kernel address during 2000
  `preadv` calls, each of which must return the full count or `EFAULT`; `readv` with 1025 entries is `EINVAL`,
  `sendmsg` with `msg_iovlen = 2^60` is `EMSGSIZE` and a `cmsg_len` past the control buffer is `EINVAL`.
- Step 15 (`OCARINA-STACK-GUARD-OK`): `make iso-stack-self-test` builds the same ISO with the kernel command line
  `ocarina.self_test=stack`. After `All subsystems ready` a kernel thread overruns a protected array (the step expects
  `[EXCEPTION] stack protector`), then `__stack_chk_fail` recurses with 512-byte frames until the guard page: the #DF
  on its IST stack prints `[EXCEPTION] kernel stack overflow` and `OCARINA-STACK-GUARD-OK`.
- Steps 3, 6, 9, 10, 11 and 12 boot with `-cpu qemu64,+smep,+smap,+umip,+rdrand,+rdseed`, so any kernel access to user memory outside
  the helpers halts with `[EXCEPTION]` and fails the step. Steps 2 and 4 keep the default CPU to cover the path without
  SMAP. Step 6 also greps `[CPU] SMEP SMAP UMIP on`.
