# Backlog: what is still missing

Status 2026-12-12, after phases H1–H7 stage 1 were merged. Each ticket is sized for one agent. The **Depends on** column
says which tickets must be merged first; tickets with no dependency in the same wave can run in parallel.
Phases: [roadmap.md](roadmap.md). Hardware matrix: [hardware.md](hardware.md).

## Quality bar for every ticket
- **No memory leaks.** Every allocation has one owner and one free path (also on error paths and process exit).
  Ticket Q1 adds a leak test to `make test`. After Q1, every ticket must keep it green.
- **No busy waiting.** Drivers block on interrupts (MSI) and wait queues. The idle CPU sits in `hlt`.
- **Pick the better algorithm.** Prefer O(1) or O(log n) structures on hot paths (scheduler, allocators, lookups, timers)
  and explain the choice in the driver/subsystem doc.
- `make test` prints `ALL TESTS PASSED`; docs are updated; no dead code, no abbreviations (see the `clean-code` skill).

## Wave A: correctness and leaks (first, everything else builds on it)
| ID | Ticket | Depends on |
|----|--------|------------|
| Q1 | **Leak test + allocator accounting.** Counters in PMM and heap (pages and bytes in use, per subsystem tag). Smoke step: run a stress program 200× (fork/exec/exit, threads, pipes, sockets, mmap/munmap, open/close, DRM buffer create/free) and require free memory to return to its baseline. Kernel debug build: heap red zones, poison on free, double-free detection | — |
| Q2 | **Fix the known leaks and lifetimes:** kernel stack of an exited thread is freed only at reap; exported DRM objects are pinned (vnode reference counting for dup/fork); zombie handling without init; USB mass-storage and block-device unregister paths; `dma_free` on every driver error path | Q1 |
| Q3 | **Scheduler IF bug:** syscalls run with IF=0 and the context switch does not save RFLAGS.IF, so IF=0 can leak into the next thread. Save and restore RFLAGS per thread; remove the virtio-gpu workaround | — |
| Q4 | Done (2026-12-12): build has 0 warnings, `WARNING_LIMIT=0` | — |
| Q5 | **Concurrency audit:** every global touched from interrupts or other CPUs gets a spinlock or is per-CPU; document lock ordering in `docs/architecture.md`. Required before S1 | Q3 |

## Wave B: performance (better algorithms)
| ID | Ticket | Depends on |
|----|--------|------------|
| S1 | **SMP scheduling:** run threads on every CPU. Per-CPU run queues, load balancing by work stealing, IPI wake-up, TLB shootdown | Q5 |
| S2 | **Scheduler algorithm:** replace the round-robin circular list with per-priority O(1) queues or an EEVDF-style virtual-deadline tree (what Linux 6.6+ uses), so interactive and game threads get low latency | S1 |
| S3 | **Tickless timer:** one-shot LAPIC/TSC-deadline timer and a timer heap (or wheel) instead of a periodic 10 ms tick; nanosecond `clock_gettime` from the TSC; HPET + CMOS RTC drivers | — |
| S4 | **Physical memory:** buddy allocator instead of the linear bitmap scan (O(log n) contiguous allocations), per-CPU page caches | Q1 |
| S5 | **Kernel heap:** slab caches for fixed-size objects (threads, vnodes, open files, packets) instead of the first-fit list; the heap grows on demand instead of a fixed 8 MB | Q1 |
| S6 | **Copy-on-write fork + demand paging + page cache** with reclaim; shared libraries are mapped once for every process | S4 |
| S7 | **Interrupt-driven drivers:** move NVMe, AHCI, xHCI, HDA, virtio and the NICs from polling to MSI/MSI-X with wait queues; AF_INET and device files notify pollers instead of being re-checked every tick | — |
| S8 | **Faster lookups:** hashed directory entries (dentry cache) in the VFS, hashed PID/TID lookup, a hash table for TCP connections | S5 |

## Wave C: hardware still not ✅
| ID | Ticket | Depends on |
|----|--------|------------|
| H7-2 | **Linux compatibility stage 2:** move to Linux 6.18 LTS, then DRM core + TTM + GEM, then `amdgpu`, `i915`/`xe`, NVIDIA open kernel modules ([plan](drivers/linux-driver-compatibility.md)) | Q2, S7 |
| H7-3 | **Linux compatibility stage 3:** `mac80211`/`cfg80211`, `mac80211_hwsim` test in QEMU, then `iwlwifi`, `rtw88`/`rtw89`, `mt76`; WPA through `wpa_supplicant` | H5-2 |
| H6-2 | **Venus (Vulkan) + blob resources + Mesa** built and running a Vulkan triangle in QEMU | Q2 |
| H5-2 | **Filesystems:** partition tables (GPT/MBR), NVMe probing for mount, ext4 write with journal, exFAT, NTFS read (Windows game libraries) | — |
| H5-3 | **Linux ABI gaps:** vfork/clone3, process groups and sessions, sigaltstack, signalfd, inotify, statfs, FIFOs, cryptographic `getrandom`, an init process (PID 1) | Q2 |
| H2-2 | **USB:** HID report-descriptor parser (gamepads, tablets), mass storage on the block layer, read/write | Q2 |
| H8 | **Audio stack:** ALSA-compatible `/dev/snd` on top of HDA, virtio-snd driver (needed by PipeWire and games) | S7 |
| HW | **Real-hardware test round:** boot on real PCs to verify r8169, igc, I219, Bluetooth, Wi-Fi detection; fix what fails | H7-2 |

## Wave D: after the hardware (UI and apps, see roadmap U1–U8)
U1 desktop shell → U2 apps and Chrome → U3 Linux games → U4 Windows games (Wine + DXVK + VKD3D-Proton) →
U5 trust → U6 everyday features → U7 permissions + malware protection → U8 editions.

## Idea: an AI datacenter node edition (part of U8, not started)
Linux wins in datacenters because of its drivers (NVIDIA, Mellanox/RDMA) and its ecosystem (CUDA, Kubernetes).
A new OS cannot replace all of that. It can win a narrow role: **a minimal, immutable OS for GPU inference and
training nodes**, running the same CUDA/PyTorch binaries through the Linux ABI and the NVIDIA open modules through
the Linux driver compatibility layer.

Where it could beat a general-purpose Linux:
- **Less jitter:** tickless (S3), CPUs reserved for the workload with no kernel housekeeping on them, huge pages by
  default. Tail latency matters for inference.
- **Smaller and safer:** no shell or package manager in production, a read-only signed image (U5), memory-safe Rust
  for new drivers, a small attack surface per tenant.
- **Fast to start and update:** boot in seconds, atomic A/B image updates.
- **Zero-copy data path:** GPU ↔ NIC (RDMA, GPUDirect) and NVMe ↔ GPU without copies through the CPU.
- **Built-in telemetry:** per-job GPU, memory and power accounting without extra agents.

Prerequisites: S1–S7, H7-2 (NVIDIA), an RDMA NIC driver (`mlx5`) through the shim, the U5 trust chain.
Competitors already in this space (minimal Linux images such as Talos and Bottlerocket, unikernels such as Unikraft)
show there is demand. They also show that the advantage must be measurable: latency, density, boot time, security.

## Audit: security and process management (2026-12-12, read-only, verified at `ab0e852`)
Critical blockers first. Every ticket lists its tests; ABI checks go into `tools/test/linux_abi_test.c` as new
`OCARINA-ABI-<AREA>-OK` areas (run by smoke step 6).

| ID | Feature | Why it matters (evidence) | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|---------------------------|-----------------------------|---------------------|-----------------|------------|------|
| SEC-1 **Critical** | User register state cannot halt the kernel | `iretq` with a non-canonical RIP faults in ring 0 after `swapgs` and halts (`hal/cpu/syscall.asm:64-66`, `idt.c:72-89`). Reachable from `rt_sigreturn` (`signal.c:384`), unchecked `sa_handler` (`signal.c:200`), ELF `e_entry` (`elf_loader.c:117`), `CLONE_SETTLS` (`process_syscalls.c:63` → `wrmsr` in `sched.c:122`). `USER_SPACE_END` includes the last canonical page (`address_space.h:7`); `MAP_FIXED` at 0 allowed (`address_space.c:152`); unknown clone flags (namespaces) silently ignored | `user_register_state_valid()` before every return to ring 3 (SIGSEGV on failure); validate handler, restorer, entry (`-ENOEXEC`), TLS (`-EPERM`); `USER_SPACE_END=0x7FFFFFFFF000`; `mmap_min_addr` 64 KiB; clone/clone3 reject unsupported flags (`-EINVAL`) | No user input halts the kernel; each case returns Linux's error | `OCARINA-ABI-HARDENING-OK`: forked children try each attack, parent checks SIGSEGV/errno; no-exception grep still passes | — | S |
| SEC-2 **Critical** | `copy_from_user`/`copy_to_user` with fault recovery, SMAP | User pointers are dereferenced directly after a range check (`task.h:142`, `signal.c:346`, `system_syscalls.c:69`); a bad pointer kills the process mid-syscall and leaks (`signal.c:297`, `exec.c:153`); double reads (`socket_syscalls.c:439`) become exploitable with SMP; SMAP impossible | Assembly helpers + sorted exception table (binary search) returning `-EFAULT`; copy structures once, validate the copy; convert Linux, DRM, NT, Mach paths; CR4.SMAP with `stac`/`clac` only in the helpers | No direct user dereference outside the helpers; SMAP on; `read()` into an unmapped page returns `-EFAULT` | ABI area with bad/read-only/`PROT_NONE` pointers on read, write, sigprocmask, uname, sendmsg, execve; grep `[CPU] SMEP SMAP UMIP on` | SEC-1; before S1 | L |
| SEC-3 **Critical** | CPU protection bits, kernel page-table hygiene | No SMEP/UMIP (`main.c:182-188`); lower-half identity map copied into `kernel_pagemap` (`vmm.c:186-191`), no Limine base revision request; MMIO mapped executable and cacheable (`vmm.c:117-131`); kernel intermediate tables created with `VMM_USER` (`vmm.c:54`); `~0xFFF` masks keep NX in addresses (`vmm.c:43,82`) | SMEP, UMIP, CR0.WP; Limine base revision 3, drop lower half; MMIO NX + uncacheable; no `VMM_USER` for higher-half tables; `VMM_ADDRESS_MASK` everywhere | Kernel faults on executing user memory; no lower-half kernel entries; no W+X kernel pages (documented exceptions only) | Boot self-test prints `OCARINA-WX-OK`; ABI test: `sidt` from user raises SIGSEGV | — | S |
| SEC-4 **Critical** | NT and Mach personalities: no arbitrary kernel read/write | `NtReadFile` writes to any address (`nt_syscalls.c:132`), unchecked `handle_ptr` (`:112`); `NtWriteFile`/`bsd_write` print kernel memory (`nt_syscalls.c:49`, `mach_syscall.c:35`); one global handle table (`ipc_bridge.c:4`); exit never frees the process; unknown Mach traps succeed (`mach_syscall.c:127`) | SEC-2 helpers on every pointer; per-process handle tables, delete `ipc_bridge`; shared process teardown; unknown traps fail | No NT/Mach call accepts a kernel address; exit frees all memory | `wintest.asm`/`mactest.asm` pass a kernel pointer, expect an error, print a marker | SEC-2, Q1 | M |
| SEC-5 **Critical** | Kernel CSPRNG, `/dev/urandom`, `/dev/random` | `getrandom` is xorshift seeded from `rdtsc` (`system_syscalls.c:50-71`); `AT_RANDOM` from an LCG (`elf_loader.c:193`), so glibc's stack canary and pointer guard are guessable; no `/dev/urandom` | ChaCha20 generator (like Linux `random.c`), RDSEED/RDRAND + interrupt jitter, reseeding, input from hardware RNGs (virtio-rng); `random_bytes()` kernel API; `getrandom` blocks until seeded, `GRND_NONBLOCK`/`GRND_INSECURE`; devfs nodes; `AT_RANDOM` from it. Replaces that item of H5-3 | `AT_RANDOM` differs between boots; RFC 8439 test vector matches | `OCARINA-RANDOM-KAT-OK` self-test; ABI test reads `/dev/urandom` (chi-square), compares `AT_RANDOM` parent vs child | — | M |
| SEC-6 **Critical** | User-space ASLR | Fixed PIE base, ld.so base (`exec.c:10-11`), stack top (`address_space.h:9`), mmap top (`address_space.c:136`), brk (`exec.c:180`) | Random per-exec bases (28 bits like Linux) for PIE, mmap, stack (+ sub-page offset), brk, interpreter; `personality(ADDR_NO_RANDOMIZE)` (Wine preloader); document layout in `linux-abi.md` | Two runs differ in all five bases; all ABI areas still pass | `OCARINA-ABI-ASLR-OK`: exec self twice, compare addresses | SEC-5 | M |
| SEC-7 **Critical** | Kernel stack guard pages, IST stacks, stack protector | 16 KiB stacks in the direct map with FXSAVE at the bottom, no guard (`process.c:33-35,92`); IST unused (`idt.c:97`, `gdt.c:38`) so overflow → triple fault; NMI/#MC can run on the user RSP; `-fno-stack-protector` (`Makefile:11`) | Stacks in a dedicated virtual range with unmapped guard pages, FXSAVE moved into `thread_t`; per-CPU IST stacks for #DF/NMI/#MC; `-fstack-protector-strong` with per-CPU canary seeded from SEC-5 (also for the Linux shim); `-ftrivial-auto-var-init=zero` | Deliberate overflow prints "kernel stack overflow" instead of a triple fault | Debug-build smoke variant greps `OCARINA-STACK-GUARD-OK`; corrupted canary prints `stack protector` | SEC-5, Q2; coordinate S1, S5 | M |
| SEC-8 **Critical** | Credentials and capabilities | Everything runs as uid 0 (`elf_loader.c:226`); `setuid` writes any value, `setres*`/`setgroups` are no-ops (`process_syscalls.c:113,206,346`); `kill` has no permission check (`signal.c:468`); `kernel/security/caps.c`, `perm.c` are dead code and `perm.c` draws GUI in the kernel | Reference-counted `credentials_t` (r/e/s/fs uid+gid, groups, capability sets), exact Linux semantics for set*id, `capget`/`capset`, `PR_SET_NO_NEW_PRIVS`, `PR_CAPBSET_*`; permission checks on kill/setpgid/prlimit/sched; `AT_*ID`, `AT_SECURE`; delete `kernel/security/` | After `setuid(1000)` the process can't regain root or signal root processes | `OCARINA-ABI-CREDENTIALS-OK` | PROC-1 | L |
| SEC-9 **Critical** | File permission checks, device ownership, peer credentials | Vnode uid/gid never checked; exec ignores the x bit (`exec.c:122`); anyone opens `/dev/input/event*`, `/dev/fb0`, `/dev/dri/card0` (`devfs.c:323`); `/dev/shm` global pool of 16 with no size bound (`devfs.c:258`); `MAP_PRIVATE`+write of a device file maps real pages writable (`memory_syscalls.c:43`); no `SO_PEERCRED` | `vfs_permission()` with owner/group/other + `CAP_DAC_OVERRIDE`/`CAP_FOWNER` in open/exec/create/unlink/rename/chmod/chown/access; devfs modes (`0660`, input/render groups); device mappings shared only; bounded per-owner shm; `SO_PEERCRED`, `SO_PASSCRED`, `SCM_CREDENTIALS` | uid 1000 can't read a 0600 root file or open `/dev/input/event0`; `SO_PEERCRED` returns peer pid/uid/gid | `OCARINA-ABI-PERMISSIONS-OK` on ext4 and ramfs | SEC-8, SEC-2 | M |
| PROC-1 **Critical** | Init (PID 1), reparenting, service supervisor | Kernel starts every program (`main.c:96,142,328`); orphans get no parent, `getppid` returns 0 (`task.c:247`, `process_syscalls.c:200`); no restart of a crashed compositor; disk autostart runs with full privileges (`main.c:331`): an autorun hole | Static `/sbin/init` (`init=` cmdline): reaps orphans, starts services from `/etc/ocarina/services` with dependencies and restart backoff, sets up `/run` `/tmp`, shutdown on SIGTERM; kernel reparents to subreaper/PID 1, protects PID 1, `kill(-1)`; remove autostart, test script via a test-only `limine.conf`. Replaces those items of H5-3 and Q2 | Kernel launches only `/sbin/init`; killed compositor returns within 2 s; orphan sees `getppid()==1` | Grep `[init] started compositor`, `[init] restarted compositor`; ABI test for reparenting/subreaper | Q2 (SEC-8 later) | M |
| PROC-2 **Critical** | Per-process CPU/memory accounting, `/proc/<pid>` | `getrusage`/`wait4` rusage are zero (`process_syscalls.c:166,318`); CPU-time clocks return monotonic time (`time.c:98`); static `/proc/self/status`, no `/proc/<pid>` (`procfs.c:29`); `sysinfo` totalram=freeram | TSC-based user/system time per thread; RSS by type, faults, peak; `getrusage`, `times`, CPU-time clocks, `/proc/<pid>/{stat,statm,status,cmdline,comm,exe,fd}`, `/proc/meminfo`, `/proc/stat` generated on read | `getrusage` within one tick of measured time; `busybox ps`/`top` work | `OCARINA-ABI-ACCOUNTING-OK`; grep `ps` output | S8 (S3 helps) | M |
| PROC-3 **Critical** | Resource limits, bounded kernel objects | `setrlimit` ignored (`system_syscalls.c:91`); unbounded threads/processes; fixed 8 MB heap, 16 KiB per pipe (`pipe.c:92`); global pools of 64 Unix sockets, 16 shm, 64 handles: one client can lock out the compositor | Per-process rlimits with soft/hard + `CAP_SYS_RESOURCE`; enforce NOFILE, NPROC, AS/DATA, STACK, CPU, FSIZE, SIGPENDING, MEMLOCK, NICE, RTPRIO; pools become dynamic, owner-charged objects | Fork bomb as uid 1000 hits `EAGAIN`, compositor stays responsive | `OCARINA-ABI-RLIMIT-OK` | PROC-2, SEC-8, S5 | M |
| PROC-4 **Critical** | Out-of-memory handling, OOM killer | Page-table allocation failure halts forever (`vmm.c:22-26`), reachable from user mmap/fork; fault-path OOM gives SIGSEGV (`address_space.c:265`) | Errors propagate from `vmm_map_page`; `oom_kill()` picks largest RSS adjusted by `oom_score_adj`, never PID 1, waits on a wait queue; emergency reserve; `[oom] killed pid N`; reclaim page cache first (after S6) | A runaway allocator is killed; system keeps running | Smoke boot with `-m 256M` runs a memory hog, greps `[oom] killed` and later markers | PROC-2 (S5 for the heap side) | M |
| PROC-5 **Critical** | Job control, controlling terminal, pseudo-terminals | SIGSTOP/TSTP/TTIN/TTOU treated as ignored (`signal.c:45`); `WUNTRACED` never reported; one global foreground group (`fd.c:72`); no `/dev/ptmx`, `/dev/pts` | Stopped state for thread groups, SIGCONT, `WUNTRACED`/`WCONTINUED`/`waitid`; pty driver with line discipline (canonical, echo, ISIG), termios ioctls, TIOCSCTTY/TIOCGPGRP/TIOCSPGRP/TIOCGPTN/TIOCSPTLCK, window size + SIGWINCH; session SIGHUP. Pty may be a separate ticket | `busybox sh` on a pty handles `&`, `fg`, `^Z`, `bg`, `^C` | `OCARINA-ABI-JOBCONTROL-OK` | PROC-1 | L |
| SEC-10 Can wait | CPU vulnerability mitigations, KASLR | Direct map of all RAM in every process, no KPTI (`vmm.c:94`); no `array_index_nospec` in dispatch (`syscall.c:34`), no `lfence` after `swapgs`; no retpoline/IBRS/`verw`; fixed kernel address | CPUID/ARCH_CAPABILITIES detection; KPTI with PCID; Spectre v1 barriers, retpoline flags, `verw`, `PR_SET_SPECULATION_CTRL`; `/sys/devices/system/cpu/vulnerabilities/*`; PIE kernel + Limine KASLR | KPTI active on `-cpu Skylake-Client`, status files correct | Extra boot greps `[CPU] KPTI on` | SEC-7, S1 | L |
| SEC-11 Can wait | seccomp-bpf, no_new_privs | Chrome sandbox, Flatpak, Steam runtime need it; U7 needs per-app syscall policy | `seccomp` strict/filter, cBPF verifier + interpreter, inherited ref-counted filters, all return actions, TSYNC; O(1) fast path without filters | libseccomp tests and Chrome's seccomp self-check pass | `OCARINA-ABI-SECCOMP-OK` | SEC-8, SEC-2 | L |
| SEC-12 Can wait | Namespaces (user, PID, mount, net, UTS, IPC) | Steam's pressure-vessel runtime (Proton games!) needs user + mount namespaces, so this is on the U3/U4 path; `linux_pid()` returns the global pid everywhere (`task.c:60`) | `struct pid` per namespace level; user namespace with uid/gid maps; per-process mount table, `pivot_root`/`chroot`/bind mounts; network namespaces; `unshare`, `setns`, `/proc/<pid>/ns/*` | `bwrap --unshare-all --ro-bind / / sh -c 'id; echo $$'` shows mapped uid and PID 1 | `OCARINA-ABI-NAMESPACES-OK` | PROC-6, SEC-8, SEC-9, PROC-1 | XL |
| PROC-6 Can wait | PID allocator, pidfd, parent-death signal | PIDs from an ever-growing counter truncated to int32 (`process.c:31`, `task.c:60`); no pidfd; no `PR_SET_PDEATHSIG`; linear lookups (`task.c:64`) | IDR-style allocator with `pid_max` and reuse, ref-counted `struct pid` (do with S8's PID hash); `pidfd_open`, `CLONE_PIDFD`, `pidfd_send_signal`, `waitid(P_PIDFD)`, pollable pidfd; `PR_SET_PDEATHSIG` | Polling a pidfd wakes on exit; PIDs wrap without collisions | `OCARINA-ABI-PIDFD-OK`; debug build with tiny `pid_max` | S8, PROC-1 | M |
| PROC-7 Can wait | ptrace, `process_vm_readv/writev`, core dumps | Crash reporters, gdb, strace, Wine debugging; fatal signals only print a serial line (`signal.c:214`) | ptrace attach/seize, peek/poke via SEC-2, registers, single-step, syscall stops, fork/exec events; Yama-style restriction; `process_vm_*`; ELF core dumps with `RLIMIT_CORE` | `strace busybox true` and gdb breakpoints work; non-parent uid 1000 gets `EPERM` | `OCARINA-ABI-PTRACE-OK` | PROC-5, SEC-8, SEC-2 | L |

Changes to earlier tickets: H5-3 loses "cryptographic getrandom" (→ SEC-5) and "init process" (→ PROC-1); Q2 loses
"zombie handling without init" (→ PROC-1) and coordinates kernel-stack allocation with SEC-7; S1 depends on SEC-2;
S5 also removes the fixed global pools that PROC-3 charges to owners.

Architectural risks found:
- Direct user-pointer dereferences in about 190 syscalls: every new syscall copies the pattern. Do SEC-2 before S1 and before the Chrome bring-up (U2).
- The global PID is used everywhere, but Proton games inside Steam's runtime need PID and user namespaces: add `struct pid` (PROC-6) early.
- Single-user design: the U7 permission prompts have nothing to enforce until SEC-8 and SEC-9 exist.
- Fixed 8 MB heap and tiny global pools make any process a denial-of-service on the whole system (PROC-3/PROC-4 need S5).
- The kernel launches programs itself and runs a disk autostart hook: no place for supervision or privilege dropping until PROC-1.
- No KPTI and guard-less kernel stacks in the direct map: design SEC-7 so SEC-10 fits later without redoing the entry paths.
