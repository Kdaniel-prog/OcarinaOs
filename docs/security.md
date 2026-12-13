# Kernel security hardening

This page describes how the kernel protects itself from user programs: safe access to user memory, CPU protection bits,
and the related tests. Tickets: SEC-1 to SEC-7 in [backlog.md](backlog.md).

## User memory (SEC-2)
Kernel code never dereferences a user pointer. Every read or write of user memory goes through the helpers in
`kernel/mm/user_memory.h`:

| Function | Returns |
|----------|---------|
| `copy_from_user(kernel_destination, user_source, length)` | 0, or `-EFAULT` |
| `copy_to_user(user_destination, kernel_source, length)` | 0, or `-EFAULT` |
| `clear_user(user_destination, length)` | 0, or `-EFAULT` |
| `copy_string_from_user(kernel_destination, user_source, capacity)` | string length; `capacity` when no NUL fits (the copy is then not terminated); or `-EFAULT` |
| `get_user(variable, user_address)`, `put_user(value, user_address)` | one object of the variable's size, same results as the copies |
| `user_range_valid(address, length)` | 1 if the range is non-NULL and lies below `USER_SPACE_END`; touches nothing (Linux `access_ok`) |

The NT and Mach personalities use the same helpers (SEC-4 ports the rest of those personalities onto them).
Linux syscall helpers built on top: `linux_copy_path_from_user` (`-EFAULT`, `-ENAMETOOLONG`, `-ENOENT` for an empty
path) and `linux_resolve_path(dirfd, user_path, out)` in `kernel/linux/task.c`.

### How a fault becomes `-EFAULT`
1. `kernel/mm/user_memory.c` rejects ranges that wrap or reach `USER_SPACE_END` (`0x7FFFFFFFF000`, Linux's
   `TASK_SIZE_MAX`: the last canonical page is never user memory, so kernel and non-canonical addresses never reach the
   copy).
2. The copy itself runs in `hal/cpu/user_copy.asm` (`rep movsb`, `rep stosb`, a byte loop for strings). Each
   instruction that may touch user memory has an entry in the `.exception_table` section: (faulting instruction,
   fixup address).
3. A page fault in kernel mode first goes to the Linux exception hook (`kernel/linux/signal.c`). For an address below
   `USER_SPACE_END` it runs the normal demand-paging and copy-on-write handler, so a helper can touch pages that are not
   mapped yet. The hook refuses instruction fetches (SMEP) and, with SMAP on, any access while `RFLAGS.AC` is clear,
   which means outside a helper.
4. If the hook cannot resolve the fault, `exception_dispatch` (`hal/cpu/idt.c`) looks the faulting RIP up in the
   exception table (`hal/cpu/exception_table.c`) and resumes at the fixup, which returns the bytes not copied. The
   C wrapper turns that into `-EFAULT`. A kernel fault with no table entry is a kernel bug and halts as before.

The table is sorted once at boot (insertion sort, three entries today) and searched with a binary search, so the lookup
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

## CPU protection bits
`cpu_enable_features` (`hal/cpu/cpu.c`) sets, on every CPU, whatever CPUID leaf 7 reports:
- **SMEP** (CR4 bit 20): the kernel faults instead of executing a user page.
- **SMAP** (CR4 bit 21): the kernel faults on any user page unless `RFLAGS.AC` is set. Only the helpers in
  `user_copy.asm` set it (`stac` ... `clac`). Interrupt and exception entries run `clac`, and `SYSCALL` clears AC through
  `MSR_FMASK`, so no handler inherits an open window from user mode or from an interrupted helper. On CPUs without
  SMAP, `stac`/`clac` would raise `#UD`, so they run only when `user_access_smap_enabled` is set.
- **UMIP** (CR4 bit 11): `sgdt`, `sidt`, `sldt`, `smsw` and `str` fault in user mode, so user programs cannot read
  kernel table addresses.
- **CR0.WP**: the kernel honours read-only pages, so a kernel write to a copy-on-write page takes the fault and copies.

The bootstrap CPU prints what it enabled, for example `[CPU] SMEP SMAP UMIP on`, or
`[CPU] no SMEP, SMAP or UMIP on this CPU`.

## Tests
- `OCARINA-ABI-USER-MEMORY-OK` (`tools/test/linux_abi_test.c`, step 6): `read`, `uname`, `rt_sigprocmask`,
  `clock_gettime`, `write`, `sendmsg` (bad header and bad payload) and `execve` (bad path, and a bad argv string in a
  forked child that must survive) with unmapped, read-only, `PROT_NONE`, kernel, non-canonical and last-canonical-page
  pointers all return `EFAULT`; a write from a read-only page still works.
- Steps 3, 6, 9, 10, 11 and 12 boot with `-cpu qemu64,+smep,+smap,+umip`, so any kernel access to user memory outside
  the helpers halts with `[EXCEPTION]` and fails the step. Steps 2 and 4 keep the default CPU to cover the path without
  SMAP. Step 6 also greps `[CPU] SMEP SMAP UMIP on`.
