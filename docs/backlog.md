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
- **Track ticket status here.** Before finishing, every agent checks *all* tickets in this file (the wave tables and
  the audit sections) against its work and marks each one it touched, right after the ticket ID:
  `✅ Done <date> (<branch>)` when every acceptance criterion and test passes, or
  `🟡 Partly done <date> (<branch>): <what remains>` otherwise. Unmarked means open. The agent's final report lists
  every ticket it marked.

## Wave A: correctness and leaks (first, everything else builds on it)
| ID | Ticket | Depends on |
|----|--------|------------|
| Q1 ✅ Done 2026-12-12 (worktree-agent-aba9300f201a9e8be) | **Leak test + allocator accounting.** Counters in PMM and heap (pages and bytes in use, per subsystem tag). Smoke step: run a stress program 200× (fork/exec/exit, threads, pipes, sockets, mmap/munmap, open/close, DRM buffer create/free) and require free memory to return to its baseline. Kernel debug build: heap red zones, poison on free, double-free detection | — |
| Q2 🟡 Partly done 2026-12-12 (worktree-agent-aba9300f201a9e8be): remaining: USB mass-storage and block-device unregister (no hot-unplug path exists yet, needs the PWR-3 device model); zombie reaping moved to PROC-1 | **Fix the known leaks and lifetimes:** kernel stack of an exited thread is freed only at reap; exported DRM objects are pinned (vnode reference counting for dup/fork); zombie handling without init; USB mass-storage and block-device unregister paths; `dma_free` on every driver error path | Q1 |
| Q3 ✅ Done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5) | **Scheduler IF bug:** syscalls run with IF=0 and the context switch does not save RFLAGS.IF, so IF=0 can leak into the next thread. Save and restore RFLAGS per thread; remove the virtio-gpu workaround | — |
| Q4 ✅ Done 2026-12-12 (hardware-drivers) | Fix the last 7 warnings: build has 0 warnings, `WARNING_LIMIT=0` | — |
| Q5 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): a sleeping kernel lock serializes kernel code, interrupt-shared data has spinlocks, lock order in docs/scheduler.md and docs/architecture.md; remaining: per-subsystem locks to replace the kernel lock, per-mount/per-device sleeping locks for the FS and block buffers once S7 drivers sleep, a serial console lock | **Concurrency audit:** every global touched from interrupts or other CPUs gets a spinlock or is per-CPU; document lock ordering in `docs/architecture.md`. Required before S1 | Q3 |

## Wave B: performance (better algorithms)
| ID | Ticket | Depends on |
|----|--------|------------|
| S1 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): per-CPU run queues, idle work stealing, reschedule IPIs, TLB shootdown, real affinity masks, per-CPU setup hooks (microcode, MCA, LAPIC LVTs) and `make test` step 10 work; remaining: CPU offline/online is only designed (docs/scheduler.md), no periodic balancing between busy CPUs | **SMP scheduling:** run threads on every CPU. Per-CPU run queues, load balancing by work stealing, IPI wake-up, TLB shootdown | Q5 |
| S2 ✅ Done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5) | **Scheduler algorithm:** replace the round-robin circular list with per-priority O(1) queues or an EEVDF-style virtual-deadline tree (what Linux 6.6+ uses), so interactive and game threads get low latency | S1 |
| S3 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): one-shot LAPIC timer (TSC-deadline when available), per-CPU timer queues, no tick on idle CPUs, nanosecond clocks from the invariant TSC or HPET, HPET and CMOS RTC drivers, ARAT check, `system_timer_resynchronize()`; remaining: poll/epoll/futex/timerfd timeouts still round to 10 ms ticks, no HPET broadcast for deep C-states | **Tickless timer:** one-shot LAPIC/TSC-deadline timer and a timer heap (or wheel) instead of a periodic 10 ms tick; nanosecond `clock_gettime` from the TSC; HPET + CMOS RTC drivers | — |
| S4 🟡 Partly done 2026-12-12 (worktree-agent-aba9300f201a9e8be): remaining: per-CPU page caches, useful once the kernel lock is split (docs/memory.md) | **Physical memory:** buddy allocator instead of the linear bitmap scan (O(log n) contiguous allocations), per-CPU page caches | Q1 |
| S5 ✅ Done 2026-12-12 (worktree-agent-aba9300f201a9e8be) | **Kernel heap:** slab caches for fixed-size objects (threads, vnodes, open files, packets) instead of the first-fit list; the heap grows on demand instead of a fixed 8 MB | Q1 |
| S6 🟡 Partly done 2026-12-12 (worktree-agent-aba9300f201a9e8be): copy-on-write fork, page cache with reclaim, shared library pages shared; remaining: the "S6 (page cache)" extension below | **Copy-on-write fork + demand paging + page cache** with reclaim; shared libraries are mapped once for every process | S4 |
| S7 🟡 Partly done 2026-12-12 (worktree-agent-add5062d902e800a2): NVMe, AHCI, virtio-blk, virtio-net, e1000/e1000e, RTL8139, r8169, igc, xHCI, HDA and virtio-snd take MSI-X/MSI/INTx and sleep on wait queues; sockets, evdev, DRM events and sound notify pollers; 0 idle wakeups with the GUI off (docs/scheduler.md). virtio-gpu commands sleep on MSI-X since 2026-12-13 (worktree-agent-ae7ea7304af18dc8b). Remaining: r8169 and igc interrupt paths untested without hardware (HW) | **Interrupt-driven drivers:** move NVMe, AHCI, xHCI, HDA, virtio and the NICs from polling to MSI/MSI-X with wait queues; AF_INET and device files notify pollers instead of being re-checked every tick | — |
| S8 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): hashed PID/TID lookup (256 buckets, `process_find_by_id`, `thread_find_by_id`); VFS dentry cache (512 hash buckets, negative entries, bounded LRU, 2026-12-13 (worktree-agent-a298c513c46ee65de)); remaining: TCP connection hash | **Faster lookups:** hashed directory entries (dentry cache) in the VFS, hashed PID/TID lookup, a hash table for TCP connections | S5 |

## Wave C: hardware still not ✅
| ID | Ticket | Depends on |
|----|--------|------------|
| H7-2 🟡 Partly done 2026-12-12 (worktree-agent-a9e46c402c50eef18): the shim moved to Linux 6.18 LTS and builds against upstream headers. Remaining: DRM core + TTM + GEM and the GPU drivers (next agent) | **Linux compatibility stage 2:** move to Linux 6.18 LTS, then DRM core + TTM + GEM, then `amdgpu`, `i915`/`xe`, NVIDIA open kernel modules ([plan](drivers/linux-driver-compatibility.md)) | Q2, S7 |
| H7-3 🟡 Partly done 2026-12-14: cfg80211, mac80211 and `mac80211_hwsim` run unmodified on the shim; `hostapd` and `wpa_supplicant` (Ubuntu packages fetched at test time) associate the two radios with WPA2-PSK (CCMP) and WPA3-SAE (GCMP), DHCP and ping cross the link, `regulatory.db` loads through the firmware loader (smoke step 14). `rtw88` and `rtw89` are linked and register their PCI drivers. Remaining: run `rtw88`/`rtw89` on a real RTL8822CE/RTL8852AE card (needs the hardware; check that the card scans and associates), and test `iwlwifi` and `mt76` on a real Intel or MediaTek card (both are linked since 2026-12-14 and register their PCI drivers; the shim has a real `struct page` with lazily backed vmemmap, page pools and page fragments; ticket 3.6) | **Linux compatibility stage 3:** `mac80211`/`cfg80211`, `mac80211_hwsim` test in QEMU, then `iwlwifi`, `rtw88`/`rtw89`, `mt76`; WPA through `wpa_supplicant` | H5-2 |
| H6-2 ✅ Done 2026-12-13 (worktree-agent-ae7ea7304af18dc8b, Venus run on QEMU 11.1 + virglrenderer 1.3): blob resources, the host-visible region, `mmap` of host blobs held until `munmap`, `SYNC_IOC_MERGE`, `/sys` + `st_rdev` discovery; unmodified Mesa draws an OpenGL ES triangle through virgl and a Vulkan triangle through Venus (smoke step 13) | **Venus (Vulkan) + blob resources + Mesa** built and running a Vulkan triangle in QEMU | Q2 |
| H5-2 ✅ Done 2026-12-12 (worktree-agent-a4b16f223529a0b93) | **Filesystems:** partition tables (GPT/MBR), NVMe probing for mount, ext4 write with journal, exFAT, NTFS read (Windows game libraries) | — |
| H5-3 🟡 Partly done 2026-12-15 (worktree-agent-a5710f5a0c090d444): `statfs`/`fstatfs` with real numbers on ext4, FAT, exFAT, NTFS and ramfs, `sendfile`, `copy_file_range`, `fallocate`, `fadvise64`, `readahead`, `sync_file_range` (`OCARINA-ABI-FILESYSTEM`); vfork/clone3, sessions, sigaltstack and the init process came with earlier work. Remaining: `signalfd`, `inotify`, FIFOs (`mknod`), hard links (`link`/`linkat`), the rest of the list in [linux-abi.md](linux-abi.md#missing-for-steam-and-proton) | Q2 |
| H2-2 ✅ Done 2026-12-12 (worktree-agent-add5062d902e800a2) | **USB:** HID report-descriptor parser (gamepads, tablets), mass storage on the block layer, read/write | Q2 |
| H8 🟡 Partly done 2026-12-12 (worktree-agent-add5062d902e800a2): ALSA controlC0 (ELEM_*, TLV), pcmC0D0p/c (full PCM ioctl set, mmap, period interrupts only) and /dev/snd/timer on HDA and virtio-snd, raw-ioctl test in smoke step 11. Remaining: `/proc/asound` (COMPAT-1); `/sys/class/sound` done 2026-12-14 (COMPAT-2), control events, per-open state, O_NONBLOCK PCM (docs/drivers/audio.md) | **Audio stack:** ALSA-compatible `/dev/snd` on top of HDA, virtio-snd driver (needed by PipeWire and games) | S7 |
| HW | **Real-hardware test round:** boot on real PCs to verify r8169, igc, I219, Bluetooth, Wi-Fi detection; fix what fails | H7-2 |

## Wave E: critical blockers from the audits (starts when the wave A–C tracks are merged)
One line = one agent. Lines in the same group can run in parallel; a later group needs the earlier one merged.
Ticket details are in the audit sections below.

| Group | Agent | Tickets, in order |
|-------|-------|-------------------|
| E1 | Kernel hardening | SEC-1, SEC-2 (first: S1 already landed with the scheduler track, see the audit risk), SEC-3, SEC-5, SEC-6, SEC-7 |
| E1 | Diagnostics and logging | BOOT-1, BOOT-2, REL-2, REL-3 |
| E1 ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de) | VFS core | refactor into open file / inode / dentry with reference counts (audit risk 2), then the rest of FS-4 (FS-1 and FS-3 done in worktree-agent-a4b16f223529a0b93) |
| E1 🟡 | Network rewrite | NET-1 ✅, NET-2 ✅, NET-3 ✅, NET-4 ✅, NET-5 ✅ |
| E2 ✅ Done 2026-12-13 (worktree-agent-a03bcbc9e8b9c0ced) | Safe user memory | SEC-4 (NT and Mach on the SEC-2 helpers) |
| E2 | Device discovery | PWR-3 driver model, COMPAT-2 (`/sys`, device numbers, uevents; plan for unmodified udevd), COMPAT-1 `/proc`, INP-1 evdev core |
| E2 | Users and processes | PROC-1 init, SEC-8, SEC-9, PROC-2, PROC-3, PROC-4, PROC-5 |
| E2 | Graphics ABI | GFX-1, GFX-2, GFX-3 |
| E3 | ACPI and laptops | PWR-1 uACPI, then PWR-2, PWR-4, PWR-5, PWR-7, PWR-6 |
| E3 | Gaming compatibility | COMPAT-3, COMPAT-4, INP-2 |
| E3 | Installation | BOOT-3, INST-1, INST-2 |
| E4 | GPU drivers | H7-2 (amdgpu, i915/xe, NVIDIA open) on the driver model (PWR-3), then GFX-5 (two GPUs, hybrid laptops, render offload) |
| E4 | Real-hardware round | HW: USB image + checklist, the owner boots it on real PCs and laptops |

"Can wait" tickets (SEC-10..12, PROC-6, PROC-7, BOOT-4, INST-3, REL-5..7, PWR-8, PWR-9, FS-5, NET-6..8, GFX-4, INP-3,
COMPAT-5, COMPAT-6) follow after E4, or earlier when a U-phase needs them (COMPAT-6 and SEC-12 are needed by Chrome and
Steam's runtime).

## Code review 2026-12-13 (REV tickets)
**Feature freeze (owner, 2026-12-13): no new features until every REV ticket below is done.** Only the review fixes, the
network rewrite (it replaces code the review rated risky) and the automated-check tooling run; other tracks resume after.
Findings, evidence and file:line references: [review/2026-12-13-code-review.md](review/2026-12-13-code-review.md); its
"Extensions to existing tickets" section adds points to Q2, Q5, S6, GFX-1, REL-2, REL-3/SEC-7, NET-1..NET-5 and the VFS core refactor.
Assignment: REV-1, REV-2 → E1 kernel hardening; REV-5, REV-6, REV-7, REV-22 → E1 VFS core; network lessons → E1 network
rewrite; REV-3, REV-11, REV-12, REV-17 → process and SMP correctness track; REV-8, REV-10 → filesystem and block fixes track, then
REV-9, REV-20, REV-21 once the VFS core refactor is merged; REV-4, REV-23 → DRM fixes track; REV-13..REV-16 → address-space
track after the SMP track; REV-18, REV-24 → shim and audio track; REV-19 → dead-code cleanup (cheap model).

| ID | Feature | Why it matters (evidence) | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|---------------------------|-----------------------------|---------------------|-----------------|------------|------|
| REV-1 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac) | Exit and exec reset the thread's user-memory hooks | B1: one `set_tid_address` + `exit` crashes the kernel; B26: robust mutexes hang when the owner dies | Clear `clear_child_tid` before writing it; exec clears `clear_child_tid` and `robust_list_head` (Linux `mm_release`); walk the robust list at exit and set `FUTEX_OWNER_DIED`; fix `docs/linux-abi.md` | No user input to `set_tid_address`/`set_robust_list` crashes the kernel; a robust mutex owner's death wakes the waiter with `EOWNERDEAD` | `OCARINA-ABI-EXIT-OK`: a forked child sets an unmapped and a read-only tid address and exits; a pthread robust-mutex test | — (SEC-2 later makes the write fault-tolerant) | S |
| REV-2 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac) | Copy iovec, msghdr and cmsg into the kernel once | B2: a double fetch makes `readv`/`recvmsg` write to kernel memory; no `IOV_MAX` in `sendmsg`; B34: cmsg length wraps | Copy the msghdr and up to `IOV_MAX` iovecs into a kernel array, validate the copy, use only the copy; `-EMSGSIZE` above `IOV_MAX`; cmsg bound `cmsg_len <= controllen - offset`; validate every SCM_RIGHTS fd before queuing any | No user-controlled pointer is read twice in readv/writev/preadv/pwritev/sendmsg/recvmsg | ABI test: a racing thread flips `iov_base` to a kernel address, expect EFAULT or a correct transfer; `msg_iovlen = 2^60` gives EMSGSIZE; an oversized `cmsg_len` gives EINVAL | — (first step of SEC-2) | S |
| REV-3 **Critical** ✅ Done 2026-12-13 (worktree-agent-a5c0f06b38ade9464): the CPU that switches away hands a dead thread to the reaper (Linux `finish_task_switch`), reference-counted Linux processes, address space freed with the last thread, exec kills and waits for the other threads and a second concurrent exec gets `-EAGAIN`; smoke step 10 `TEARDOWN` (200 forks of multithreaded children on 4 CPUs, two execs at once, no leak); the step-9 leak test also passes on 4 CPUs | SMP-safe thread, zombie and address-space teardown | B3: stacks, `thread_t`, zombies and page maps are freed while still in use on another CPU; B18: two concurrent execs spin forever | Free threads and zombies and run exec cleanup only when `sched_thread_finished()`; reference-counted address space, released after the last CPU has switched away (Linux `mmdrop`); exec waits on a wait queue and refuses a second concurrent exec (`de_thread`); delete the stale "one CPU" comment | A fork/exit/exec storm on 4 CPUs runs without faults or leaks | Smoke step: 4-CPU QEMU, 200× multithreaded fork/exec/exit with the leak counters (Q1), plus two threads exec'ing at once | — | M |
| REV-4 **Critical** ✅ Done 2026-12-13 (worktree-agent-a4b5adee3e75c780a) | DRM object lifetime, isolation and limits | B4: any client maps any buffer; B5: handle/object races since commands sleep; B43/B44: unchecked sizes and counts | Allow `mmap` only for objects the caller holds a handle to; remove the handle/object from its table before any sleeping host command, or a per-device DRM sleep lock; size caps and checked arithmetic; cap `num_bo_handles` and `count_connectors` (`-EINVAL`) | A second client cannot map the compositor's scanout; concurrent create/close/mmap does not crash or leak | `drm_test`: a second process mmaps a foreign offset (expects failure); 2-thread create/close/mmap stress with the leak counters | — (coordinate with GFX-1) | M |
| REV-5 **Critical** ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de): B6 (fd references across blocking read/write/positional I/O/ioctl/getdents/epoll), B7 (driver open errors returned, real access mode, O_PATH skips the driver), B20 (close_range flags), B35 (atomic PIPE_BUF writes), B36 (positional I/O passes the offset; MSG_DONTWAIT is a per-thread flag for the running call), ABI area `OCARINA-ABI-DESCRIPTORS`, second PCM open gives EBUSY in `alsa_test` (step 11) | File references held across blocking syscalls; correct open semantics | B6: close during a blocking read is a use-after-free; B7: driver `open` errors are ignored; B20, B35, B36 | fdget/fdput reference on every syscall that can sleep; `vfs_retain` returns the driver's error and passes the real access mode, skipping `O_PATH`; positional and per-call I/O pass offset and flags instead of rewriting the open file; `CLOSE_RANGE_CLOEXEC`/`UNSHARE` with Linux values; pipe writes up to `PIPE_BUF` atomic | Closing an fd in another thread lets a blocked read finish safely, as on Linux; a second open of a busy PCM fails with EBUSY and leaves the first stream alone | ABI tests: close-while-read on pipe and socket; second PCM open; `close_range(CLOEXEC)`; 2 writers of 4096-byte records to one pipe never interleave | VFS core refactor (same area) | M |
| REV-6 ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de): B8 (interests tied to the open file and removed at its last release, ELOOP for loops and depth over 4, epoll files referenced while waiting); per-object wait queues with callbacks and exclusive entries on pipes, AF_UNIX, AF_INET (TCP notify hook), eventfd, timerfd (kernel timer), epoll, evdev, devfs input, DRM and ALSA (no signalfd exists); poll tables (`poll_wait`); epoll interests in an AVL tree and a ready list fed by wake-up callbacks (epoll_wait O(ready)); EPOLLET, EPOLLONESHOT and EPOLLEXCLUSIVE; deferred wake-ups from interrupt handlers; `io_queue` and `linux_io_notify` deleted; ABI area `OCARINA-ABI-EPOLL` extended (pipe edges, oneshot, exclusive, 1000 watched files) | epoll correctness and per-object wait queues | B8: dangling fd table after fork, nested-epoll stack overflow, lost EPOLLET edges; global `io_queue` wakes every sleeper on every event | One wait-queue type with separate entries (a thread on many queues); poll-table registration per file; epoll interests tied to the open file and removed on release; ELOOP with depth 4; edge detection by wake-up sequence or ready list; balanced tree + ready list; delete `io_queue` and `linux_wait_queue_t` | Go and libuv event loops work; a write to one pipe wakes only its waiters | ABI tests: fork + parent exit + child epoll; A-in-B-in-A gives ELOOP; EPOLLET drain-then-write; wake count per write in a debug counter | REV-5 | L |
| REV-7 ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de): B9 (vnode reference counts free ramfs nodes only when unlinked and unreferenced), B30 ("."/".." as last component rejected in the VFS with Linux errors), B33 (".." resolved by the walk after symlinks, dirfd paths from live dentries, canonical cwd), B37 (subtree, ENOTDIR, EISDIR rename checks), hashed ramfs directory entries and a cookie-based readdir cursor, ABI area `OCARINA-ABI-PATHS` on ext4, FAT32 and ramfs | ramfs and path-walk correctness | B9: open ramfs directories freed; B30: `rmdir("d/.")` frees live FAT clusters; B33: textual `..`; B37: rename into own subtree | Open counts for every ramfs node type; VFS rejects "." and ".." as the last component (EINVAL/ENOTEMPTY like Linux); walk from the dirfd vnode with real `..` and symlinks; rename checks (subtree, ENOTDIR, EISDIR); stable readdir cursor; hashed directory entries | `rmdir` of an open directory leaves it readable until close; Linux results for the `..`/symlink cases | ABI tests for each case on ramfs, ext4 and FAT | VFS core refactor | M |
| REV-8 **Critical** ✅ Done 2026-12-13 (worktree-agent-adce8810e7921afc0; indirect-mapped ext2/3 files are still released in one transaction, fuzz seeds wait for the fuzz tooling) | ext4 allocation and truncate correctness | B11: crafted extent root overflows the heap at mount; B12: ENOSPC on fresh mkfs.ext4; B13: half-committed truncate cross-links blocks; B45: no 4Kn | Validate the root header on every extent path; initialize `BLOCK_UNINIT`/`INODE_UNINIT` groups in the transaction; truncate in per-transaction batches under orphan protection; discard the transaction and reload the node on any error; sector sizes up to the block size; EFBIG where Linux returns it | Fill a fresh `mkfs.ext4` 1 GiB volume to 95 %; delete a 40 GiB sparse file; `e2fsck -fn` is clean after each | Extend `make_linux_disks.sh`: crafted root with `eh_entries > 4` (expect rejection), fill test, big-truncate test, then host `e2fsck` | — | M |
| REV-9 ✅ Done 2026-12-13 (worktree-agent-ae8b7ea7fbd041696): `kernel/lib/byte_order.h`, `memory.h` (`rep movsb`/`rep stosq`), `unicode.c` shared by FAT, exFAT and NTFS; user memory copied in 64 KiB chunks outside FS locks; EXFAT-MMAP-READ and FAT-UNICODE-NAME in step 12 | Shared filesystem helpers | B14: exFAT/NTFS deadlock on fault into an mmapped page; B32: FAT long names garbled; byte loops and `read16/32` copied six times | One chunked user-copy helper that touches user memory outside FS and block locks; `kernel/lib/byte_order.h`; `kernel/lib/unicode.c` (UTF-8 ↔ UTF-16) for FAT, exFAT, NTFS; `kernel/lib/memory.h` with `rep movsb`/`rep stosq`; remove the per-file copies | `read()` into a not-yet-faulted mmap of a file on the same exFAT volume completes; "Café.txt" round-trips on FAT | ABI test for both; grep finds no private `copy_bytes`/`read32` in `kernel/vfs` | — | M |
| REV-10 ✅ Done 2026-12-13 (worktree-agent-adce8810e7921afc0, worktree-agent-a187c41c07875b490: USB Bulk-Only reset recovery, INTx routing from ACPI `_PRT` through uACPI, NVMe timeout retry; `make test` step 17 forces both faults) | Device input validation and command timeouts | B15: sector size from the device hangs all I/O; B28: timed-out commands complete later into reused buffers; B16, B29, B47, B59, B60 | `block_device_register` accepts only sane sector sizes; validate `bMaxPacketSize0`, HID logical/report ranges, HDA node counts, NVMe LBADS; bounded PCI capability walk; one shared submit-and-wait helper that matches completions by ID/TRB and aborts or resets on timeout before buffer reuse | No device-reported value can hang or corrupt the kernel; a forced timeout does not complete the next command | HID parser self-test with hostile descriptors (test build only); QEMU fault injection where available (`-device nvme` with a stalled queue) | — | M |
| REV-11 ✅ Done 2026-12-13 (worktree-agent-a5c0f06b38ade9464): 256 hashed buckets with per-bucket locks, `FUTEX_WAKE_OP` through a `lock cmpxchg` loop on user memory with sign-extended arguments and shift masking, Linux requeue counting; smoke step 10 `FUTEX` (4 threads on one word, encoding, requeue counts) | Futex correctness and scale | B17: non-atomic FUTEX_WAKE_OP with undefined shifts; one global waiter list | Atomic `lock cmpxchg` op on the user word; sign-extended 12-bit arguments and shift checks; hash buckets with per-bucket locks | WAKE_OP matches Linux under contention | ABI test: 4 threads hammering WAKE_OP on one word, final value checked | — | S |
| REV-12 ✅ Done 2026-12-13 (worktree-agent-a5c0f06b38ade9464): saturating timespec, `tv_nsec` checks, `real_blocked`, queued real-time signals with `si_value`, `rt_sigqueueinfo`/`rt_tgsigqueueinfo`, syscall restart marker, `force_sig` reset; `OCARINA-ABI-SIGNALS2-OK` | Signal and time semantics | B24: timespec overflow; B25: blocked SIGCHLD dropped; B51, B52; real-time signals not queued | Saturating timespec conversion and `tv_nsec` validation; `real_blocked`; queued real-time signals with `si_value`; explicit in-syscall restart marker; `force_sig` resets a blocked handler | `sleep infinity` sleeps; block-SIGCHLD + `sigtimedwait` returns; `sigqueue` delivers every value | ABI area `OCARINA-ABI-SIGNALS2-OK` | — | M |
| REV-13 ✅ Done 2026-12-13 (worktree-agent-a7f431aa873dacd3f) | Memory-mapping correctness fixes | B21: DONTNEED ignored across regions; B22: split device mappings map the wrong pages; B27: mremap copies; B53 | DONTNEED and other range operations walk every region; `region_split` moves `device_physical`; mremap moves PTEs and keeps shared and file mappings; hint wrap check; protection-aware `address_space_write`; VM_MAYWRITE | jemalloc `calloc` after DONTNEED returns zeros; a partly unmapped `/dev/fb0` mapping shows the right pixels | ABI tests for each | — | S |
| REV-14 ✅ Done 2026-12-13 (worktree-agent-a7f431aa873dacd3f): range tree (AVL from `balanced_tree` with the largest gap per subtree), region merging, `vmm_walk_range`, TLB gather with range shootdowns | Address-space structure that scales | Region list O(n) with no merging; per-page loops over whole reservations; one IPI per page; B23 | VMA balanced tree with max-gap per node (reuse `balanced_tree`), region merging; page-table range walker that skips empty levels; batched TLB gather with full flush above 33 pages; pages freed after the flush | fork/exit of a process with a 1 TiB `PROT_NONE` reservation takes under 1 ms; 10000 mmaps stay O(log n) | Benchmark step with serial timing; leak counters stay flat | REV-13 | L |
| REV-15 ✅ Done 2026-12-13 (worktree-agent-a7f431aa873dacd3f): no ISA zone (no supported device needs one) | DMA addressing limits | B42: 32-bit DMA devices get memory above 4 GiB | PMM DMA32 zone (and ISA-low if needed); `dma_allocate` with an address limit; AHCI S64A, HDA 64OK, xHCI AC64, rtl8139/r8169 honour it; shim `dma_alloc_attrs` uses the device's coherent mask | Every DMA buffer fits its device's mask | Smoke boot with `-m 6G` and a self-test that checks every driver's buffers are below the mask | — | S |
| REV-16 ✅ Done 2026-12-13 (worktree-agent-a7f431aa873dacd3f): 512 GiB window in PML4 entry 507; the kernel framebuffer keeps Limine's WC mapping, `ioremap_wc` uses PAT entry 5 | Kernel `ioremap` and `iounmap` | 1 GiB bump window, never unmapped, 4 KiB pages, halts when full; real GPU BARs will fill it | Range allocator over a larger kernel window; `iounmap`; 2 MiB pages when aligned; uncached by default, write-combining for framebuffers (PAT); failure returns NULL instead of halting; delete the copied hex printers in `vmm.c` | Mapping and unmapping a 2 GiB BAR 100× works | Self-test in the test build | SEC-3 | M |
| REV-17 ✅ Done 2026-12-13 (worktree-agent-a5c0f06b38ade9464): ICR writes with interrupts off, `timer_event_cancel` waits for a running callback (del_timer_sync), exclusive waiters and FIFO sleep-lock hand-off, one TSC microsecond delay for `poll.h` and the shim; smoke step 10 `SHOOTDOWN` (mprotect storm while threads wake each other through pipes, not a NIC flood) | IPI, timer and wait-queue primitives | B19: misdirected IPI hangs a shootdown; B50: timer cancel does not wait for a running callback; sleep locks wake every waiter | `local_apic_send_ipi` with interrupts disabled (or x2APIC); `timer_event_cancel_sync` that waits for a running callback; exclusive waiters and `wake_one`; sleep-lock hand-off; one TSC-based microsecond delay replacing port-0x80 loops in `poll.h` and the shim | No IPI is lost under a shootdown + wake-up stress; a sleep-lock release wakes one waiter | Smoke step: 4 CPUs, mprotect storm while a NIC interrupt floods wake-ups | — | S |
| REV-18 ✅ Done 2026-12-13 (worktree-agent-a67fbc12505a44171): shim threads without a limit in one process, freed when they end; workqueue errors instead of `BUG_ON`; one `irq` thread per line with a real `synchronize_irq`; `wake_up_process` always wakes plus barrier state setting; `current` refreshed on every entry and after sleeping VFS calls; "scheduling while atomic" warning; `timer_list` in an ordered `timerqueue`; two boot self-tests in smoke step 7 | Linux shim threading correctness | B38-B41: lost interrupt wake-ups, wrong `current`, no-op `synchronize_irq`, panic at 16 threads | Growable thread table and errors instead of `BUG_ON`; one thread per interrupt and a real `synchronize_irq`; `set_current_state` with barriers; `current` set on every entry and after sleeping bridge calls; debug `BUG` when blocking inside RCU or spinlock sections; shim timers on `kernel/sched/timer.c` | `mac80211_hwsim` passes with 64 workqueues; `free_irq` during an interrupt storm is safe | Shim self-test in the test build; smoke step 14 still passes | — (before H7-2 GPU drivers) | M |
| REV-19 🟡 Partly done 2026-12-13 (worktree-agent-ac69590e3f8d1a6a3): `hal/image`, `psf`, `font_data.h`, the render-target stack, ellipse/gradient/shadow primitives, the unused cursor API, `font_atlas_str_w`/`glyph_h` and the dead-code lines are deleted. Remaining: `boot_flow.c` splash and modal (`gfx_fill_rect`, `font_atlas_draw_str`, `gfx_cursor_hide/show`) and the `mouse.c` cursor (`gfx_cursor_init/move`) still draw from the kernel until U1; abbreviations, one-line comments and helper dedupe are untouched | Delete dead and misplaced kernel code | `hal/image` is never called; kernel GUI code in `boot_flow.c`, `mouse.c`, `gfx.c`, `psf.c`, `font_atlas.c`; abbreviations and multi-line comments in `vmm.c`, `devfs.c`, `procfs.c`, `kbd*` | Delete `hal/image`; move the boot screen and cursor drawing to userspace (or drop them) so `hal/display` keeps only mode-setting; rename `kbd*`; one-line comments; dedupe helpers (rename commit first, as the skill says) | `make test` passes, `hal/image` gone, no `gfx_*` calls from `kernel/` | Build ratchet; grep checks for `gfx_` in `kernel/` and `hal/input` | — (coordinate with U1) | M |
| REV-20 ✅ Done 2026-12-13 (worktree-agent-ae8b7ea7fbd041696): zeroed extends (ABI-EXTEND-ZEROS), per-node cluster run cache, hashed `BAxxxx~N` aliases, write-back FAT sector, exFAT bitmap in memory, NTFS runlist and index-root cache; 1 GiB FAT read linear (FAT-LARGE-READ) | FAT and exFAT behaviour and speed | B31: stale bytes after extend; O(n²) chain walks; up to 999999 scans per create; double writes | Zero the gap on extend; per-node cluster cache; hashed 8.3 aliases; zero only directory clusters; exFAT in-memory bitmap with word scans; NTFS runlist and index-root cache | Reading a 1 GiB FAT file is linear in time; extending shows zeros | Timed read in the smoke step; ABI test for extend | REV-9 | M |
| REV-21 ✅ Done 2026-12-13 (worktree-agent-ae8b7ea7fbd041696): htree lookup and insert (leaf, index and root splits), descriptors in memory, run allocation with 64-bit bitmap word scans (contiguous runs as extents, not a separate buddy bitmap), group commit thread (5 s, 1 MiB, sleeps when idle) with per-operation undo, resizable node hash freed through the dentry LRU, `crc32` instruction; 100000 creates stay flat (EXT4-MANY-FILES), 1 GiB write in a handful of commits (EXT4-LARGE-WRITE), host `e2fsck` clean | ext4 speed | Linear directories, the first insert destroys the htree, reread descriptors, a commit per 128 KiB, vnode caches that never shrink | htree lookup and insert; in-memory group descriptors with buddy-style allocation; jbd2-style group commit thread that sleeps when idle; resizable vnode hash with LRU eviction; `crc32` instruction for CRC32C | Creating 100000 files in one directory stays O(log n) per file; a 1 GiB write makes at most a few dozen commits | Timed smoke step; host `e2fsck` | REV-8 | L |
| REV-22 ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de): per-vnode radix tree of cached pages (invalidation over present pages only), per-vnode dirty lists for fsync, targeted dentry invalidation instead of a full flush, B10 fixed by vnode reference counts; active/inactive lists move to MEM-3 (they need the reclaim thread); no separate benchmark | Page cache and name cache indexing | Fixed 1024 buckets, O(range) invalidation, full name-cache flush on every unlink; B10 window | Per-vnode radix tree or xarray; invalidation over present pages only; targeted name-cache invalidation before the filesystem call; active/inactive lists | Deleting a 4 GiB cached file costs O(cached pages); unlink in a build keeps the hit rate | Benchmark and ABI tests | VFS core refactor | M |
| REV-23 ✅ Done 2026-12-13 (worktree-agent-a4b5adee3e75c780a): id tables (idr-like radix tree), AVL range allocator for host-visible memory, scatter-gather GEM backing (`kernel/mm/page_runs.c`, chunked like `sg_table`), page-wise mmap, fast copies, 10000 objects per file tested; `drm_device` + `drm_driver_t` ops table (core and driver ioctls indexed by number); virtio-gpu on `hal/bus/virtio.c` with 16 commands in flight as indirect descriptors, completed by interrupt only; execbuffer staging in scatter-gather runs; exact fence tracking for `VIRTGPU_WAIT`; step 10 `OCARINA-DRM-FRAGMENTED-OK` (512 MiB texture on fragmented memory); step 9 leak test on 4 CPUs | DRM scalability and device model | Fixed tables of 64/128/8/16 with linear search; quadratic host-visible allocator; contiguous backing; DRM core wired to virtio-gpu; duplicated virtio transport | `drm_device` struct + driver ops table; idr/xarray handles; interval allocator; scatter-gather backing; virtio-gpu on `hal/bus/virtio.c` with several commands in flight; fast copies | 10000 buffer objects per client; a 512 MiB texture allocates on a fragmented system | `drm_test` stress; Venus step still passes | REV-4 | L |
| REV-24 🟡 Partly done 2026-12-13 (worktree-agent-a187c41c07875b490): every HDA controller and codec, one card per codec with analog cards first, per-card sleep lock, state set before stop, heap control buffer; two controllers play in `make test` step 17. Remaining: the acceptance check on a real PC with a discrete GPU (lab PC, RX 6500 HDMI codec beside the onboard codec), because QEMU has no HDMI codec | Audio: several HDA controllers and per-card locking | B46: HDMI audio found before analog; B48: card operations race when they sleep | Per-controller HDA state, several codecs, analog preferred, HDMI as its own card; per-card sleep lock; state set before sleeping operations; no static ioctl buffers | A machine with a discrete GPU plays through the analog jack | QEMU with two `intel-hda` devices; ALSA test on each card | — | M |

## Wave D: after the hardware (UI and apps, see roadmap U1–U8)
U1 desktop shell → U2 apps and Chrome → U3 Linux games → U4 Windows games (Wine + DXVK + VKD3D-Proton) →
U5 trust → U6 everyday features → U7 permissions + malware protection → U8 editions.

**MACAPP-1 (owner, 2026-12-13, after U4):** macOS command-line programs through Darling as a package, in userspace on the Linux ABI (its `darlingserver` emulates Mach IPC, so no kernel code). GUI apps and games stay limited: Darling's Cocoa/AppKit is incomplete and there is no Metal. Fix our Linux ABI where Darling fails, never add Mach code back to the kernel (REPO-2).

### Privacy alerts (owner, 2026-12-13; roadmap U7)
| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| PRIV-1 | Block and report unpermitted data collection, for every app | **Consent is mandatory and enforced, not advisory (owner, 2026-12-13):** protected resources are denied by default and handed out only by the permission service after the user's answer; an app whose answer is *Ask* blocks in the request (the call sleeps on a wait queue until the prompt is answered, with a timeout that counts as Don't allow) instead of failing; the notification for a blocked attempt offers Allow once / Always allow / Keep blocking. **Enforce at the source, then report:** screenshots and screen recording only through the compositor's capture protocol, which checks the app's permission (Wayland clients cannot read other windows by design); input devices (`/dev/input`, global key grabs) only for the compositor and permitted apps (SEC-9); personal files through a portal-style file permission; camera and microphone device nodes per app. Every denied attempt goes to a permission service that rate-limits and groups events and sends a notification (app, what, when) as in docs/ui-design.md → Privacy alerts. Behaviour rules for suspected theft (reads of browser credential and cookie stores, wallet files, mass reads of personal files followed by network upload) pause the app and raise a red alert (U7 malware protection). Live in-use indicator for camera, microphone, screen capture and location. All events in Privacy & permissions → Recent activity and in the audit log for the Business edition (ENT-4). Business edition: answers locked by the administrator's policy (ENT-6) cannot be changed by the user, and the prompt offers no Allow for them. No idle cost: events are pushed, never polled | A test app that tries a screenshot, a key grab and a read of `~/.mozilla` without permission is blocked each time and exactly one grouped notification per kind appears; a permitted app works and shows the indicator | Smoke test with a scripted offending client and the compositor log | U1, U7, SEC-8, SEC-9, SEC-11 (per-app policy), ENT-4 | L |

### Everyday features asked for by the owner (2026-12-12; roadmap U6)
| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| DESK-1 | Recycle Bin | freedesktop.org Trash specification (`~/.local/share/Trash`, `.Trash-<uid>` on other drives) so Linux apps (`gio trash`) and Windows apps through Wine (whose shell32 maps the Recycle Bin to the XDG trash) share one bin; restore to the original path; size cap per drive (default 10%), optional auto-empty after 30 days; the shell watches the trash folders with inotify (no polling) to switch the desktop and taskbar icon between empty and full (docs/ui-design.md) | Deleting one file turns the icon full; Restore puts it back; emptying turns it empty | Delete + restore + empty script, icon state from the compositor log | U1, inotify, writable home (H5-2 ext4 write) | S |
| DESK-2 | Restore points on disk | Like Windows System Restore: a restore point holds system files, settings and installed apps (Wine prefixes included), not personal files; created automatically before every app install or removal, driver install and update, plus daily and by hand; stored on the system disk or another chosen disk with a space cap (default 5%, oldest removed first); restore from Settings → System → Recovery or from the boot menu when the system does not start. First version: Timeshift-style hard-linked copies on ext4 (only changed files take space); later block-level or reflink snapshots. Builds on the INST-3 A/B system slots | Install an app, restore the previous point: the app is gone and the system boots | QEMU: create point, change system, restore, reboot, check | H5-2 ext4 write, INST-3, BOOT-4 | L |
| DESK-3 | Shared folders on the network | **Server:** right-click a folder → "Share on the network": choose people (accounts, ENT-1) or everyone, read only or read and write; SMB 3 compatible with Windows, macOS and Linux (ksmbd-style in-kernel server through the Linux compatibility layer or Samba in userspace; pick the lighter one that passes the Windows interop test); SMB1 off, signing and encryption on, password-protected sharing by default; only on networks marked Private, never on Public. **Client:** File Explorer → Network finds PCs through WS-Discovery (Windows) and mDNS/DNS-SD (Linux, macOS); open `\\pc\share` or `smb://pc/share`, "Map network drive" with a drive letter for Wine apps. **No idle cost:** the server runs only while at least one folder is shared | A Windows 11 PC opens and writes a folder shared from OcarinaOs, and OcarinaOs opens a Windows share | QEMU guest-to-guest SMB test with Samba `smbclient`; Windows interop on real hardware | NET-1..NET-5, SEC-9, ENT-1, U1 | L |

## Memory: RAM, stack, heap and swap (owner, 2026-12-13)
Design: [memory.md](memory.md#planned-separation-process-layout-reclaim-and-swap-owner-2026-12-13). Kernel parts are hardware-phase work (after the REV freeze); the Settings dialog waits for U-phases.

| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| MEM-1 ✅ Done 2026-12-14 (worktree-agent-a7f431aa873dacd3f; `RLIMIT_MEMLOCK` is enforced by `mlock`, which came with MEM-2) | Stack limits and guard gap | Main stack grows to `RLIMIT_STACK` (setrlimit honoured, `unlimited` allowed) instead of the fixed `USER_STACK_SIZE`; 256-page `stack_guard_gap` that `mmap` never fills; `RLIMIT_DATA`, `RLIMIT_AS`, `RLIMIT_MEMLOCK` enforced | Deep recursion gets SIGSEGV with the alternate signal stack; `ulimit -s 16384` gives 16 MiB | `OCARINA-ABI-STACK-OK` | SEC-6 | M |
| MEM-2 ✅ Done 2026-12-14 (worktree-agent-a7f431aa873dacd3f) | Heap give-back | `MADV_FREE` (lazy, reclaimed under pressure), `MADV_DONTNEED` on every anonymous kind, `brk` shrink frees pages, `mlock`/`munlock` | glibc `malloc_trim` lowers RSS; MADV_FREE pages vanish only under pressure | `OCARINA-ABI-MADVISE-OK`, leak test | — | S |
| MEM-3 ✅ Done 2026-12-14 (worktree-agent-a7f431aa873dacd3f; anonymous pages age in the page tables, see memory.md "Reclaim"; cgroup memory controller hook noted there for the cgroup ticket) | Watermarks and reclaim thread | min/low/high watermarks; a reclaim thread woken below *low* (wait queue, no polling); direct reclaim below *min*; split active/inactive LRU for file and anonymous pages; `vm.swappiness` | A 2× RAM file read keeps a running program's pages resident | Boot test with `-m 256M` reads a large file while a resident-set check runs | S6 | L |
| MEM-4 ✅ Done 2026-12-14 (worktree-agent-a7f431aa873dacd3f; PSI triggers are checked when a stall ends, see memory.md "Out of memory"; the notification moved to MEM-8) | Overcommit, OOM killer, PSI | `vm.overcommit_memory` 0/1/2 with `Committed_AS`/`CommitLimit`; OOM killer by `oom_score` and `oom_score_adj` (compositor and services -1000); `/proc/pressure/memory` with triggers; notification names the closed app | A runaway allocator is killed, the compositor survives | `OCARINA-ABI-OOM-OK` in a 256 MiB boot | MEM-3 | M |
| MEM-5 ✅ Done 2026-12-14 (worktree-agent-a7f431aa873dacd3f; ChaCha20 instead of XTS-AES, zstd moved to MEM-9, batched TRIM to MEM-10; see memory.md "Swap") | Swap core and zram | Linux `SWAPSPACE2` format; `swapon`/`swapoff`/`/proc/swaps`; swap entries in non-present PTEs, swap cache, per-CPU slot clusters, readahead, batched TRIM; priorities with round-robin striping; zram (lz4, zstd) on by default at 50% of RAM, priority 100; per-boot random-key encryption of disk swap | busybox `mkswap`/`swapon` work; a 512 MiB workload completes in a 256 MiB guest | Boot test with zram + a swap partition, checks `/proc/swaps` and data integrity after swap-in | MEM-3, H5 | XL |
| MEM-6 | Swap files and system-managed size | Swap files on ext4 (fixed extent map, reject holes and FAT/exFAT/NTFS); userspace service grows/shrinks swap files on PSI and commit pressure (no timers); never on removable drives | System-managed mode adds a file under pressure and removes it when empty | Scripted pressure boot | MEM-5, MEM-4 | M |
| MEM-8 🟡 Partly done 2026-12-15 (worktree-agent-a5710f5a0c090d444): `/proc/vmstat` `oom_kill` counts every victim (checked in `OCARINA-ABI-OOM`), the kernel log line existed. Remaining: the shell notification naming the closed app (read aloud) and the app launcher's `oom_score_adj` 0 (compositor, U-phase), `memory.events` `oom_kill` (needs a cgroup memory controller, CGROUP-2) | Out-of-memory notification | The OOM killer reports each kill to userspace (Linux: `memory.events` `oom_kill` in the cgroup, `/proc/vmstat` `oom_kill`, a kernel log line); the shell shows a notification naming the closed app (read aloud); the app launcher starts apps with `oom_score_adj` 0 (the compositor has -1000) | A runaway app is closed with a notification that names it | UI test with the compositor (later phase) | MEM-4, U-phase | S |
| MEM-9 | zstd for zram | zstd compressor (kernel-side, small window) selectable per zram device like Linux `comp_algorithm`; LZ4 stays the default | Compression ratio of a desktop working set improves over LZ4 | Round-trip test on the host and the swap boot test with zstd | MEM-5 | M |
| MEM-10 🟡 Partly done 2026-12-15 (worktree-agent-a5710f5a0c090d444): block-layer `block_discard` with AHCI DATA SET MANAGEMENT TRIM, NVMe Dataset Management deallocate and virtio-blk discard, `BLKDISCARD` on block nodes, boot self-test in step 4 (`discard verified` on all three). Remaining: swap discards freed clusters in batches (`SWAP_FLAG_DISCARD`, needs a deferred worker because `swap_free` runs under locks), ext4 `discard` mount option and `FITRIM`, QEMU `unmap` counters on the host side | Discard (TRIM) swap and filesystems | Block-layer discard operation, AHCI DSM TRIM, NVMe Deallocate and virtio-blk discard; swap discards freed clusters in batches (`SWAP_FLAG_DISCARD`), ext4 `discard`/`FITRIM` | Freed swap clusters reach SSD as discards | QEMU discard counters on NVMe and virtio-blk disk | MEM-5, H5 | M |
| MEM-7 | Settings: Virtual memory per drive | Settings → System → Storage → Advanced → *Virtual memory* (Windows-style): per internal drive *No swap* / *System managed* / *Custom size* (initial, maximum in MiB), priority, zram size, current usage; admin rights required (ENT) | Choices persist and take effect without a reboot where possible | UI test with the compositor (later phase) | MEM-6, U-phase, ENT-2 | M |

**cgroup v2 memory controller (for the cgroup ticket, not part of MEM-1..5):** reclaim and the OOM killer are
global today. The hook points are `page_allocate_reclaiming` in `kernel/mm/reclaim.c` (charge the page to the
task's group; over `memory.high` reclaim from the group, over `memory.max` fail or OOM inside the group), the
scanner callback `reclaim_set_scanner` (scan only the group's address spaces) and the OOM victim choice
(candidates from the group only). See [memory.md](memory.md#reclaim).

## Kernel, distributions and real GPUs (owner, 2026-12-13)
Plan: [architecture.md](architecture.md#kernel-and-distributions-owner-2026-12-13), [hardware.md](hardware.md#plan-for-real-gpus-owner-2026-12-13).

| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| REPO-1 | Folder split: kernel and distributions | One mechanical commit: kernel (`kernel/`, `hal/`, shim) under the kernel folder, `userspace/` under `distributions/desktop/`, server parts under `distributions/server/`; Makefile, docs, skills and CLAUDE.md layout updated | `make test` green; no other change in the commit | `make test` | all open branches merged | M |
| REPO-2 | Remove the macOS personality (owner, 2026-12-13) | Delete `kernel/macos/` (Mach-O loader, BSD/Mach traps), `userspace/mactest.asm`, its Limine module (renumber the module order in `boot/limine.conf` and `main.c`), the Mach hooks in `main.c`, `syscall.c` and `process_release`, the `OCARINA-MACH-*` markers and the Makefile rules; update `CLAUDE.md`, `architecture.md`, `roadmap.md`, `security.md`, `testing.md`. If macOS programs are ever wanted, Darling runs them in userspace on the Linux ABI | No Mach-O code or doc reference left; `make test` and `make analyze` pass | Smoke test without the Mach markers | All running agent branches merged first (touches `main.c`, `syscall.c`, Makefile, smoke test) | S |
| GPU-0 | Hardware lab | The owner's spare PC (Intel i5-12400F without integrated graphics, AMD Radeon RX 6500 = RDNA2 Navi 24, 500 GB HDD): headless Debian host reached over SSH, VT-d on, the only GPU freed from the host console (`video=efifb:off`) and bound to `vfio-pci`, QEMU VFIO passthrough. Later, bare-metal USB boots on the owner's main PC (Ryzen + RX 9070, RDNA4) test the newest generation; `make test-hardware` boots OcarinaOs with the card; network log for bare-metal USB boots | The card is enumerated in the guest; logs collected automatically | `make test-hardware` | — | M |
| GPU-1 | Upstream DRM core through the shim | Linux DRM core, KMS helpers, GEM shmem, TTM, dma-buf, dma-fence, drm_sched in the shim; `/dev/dri` routes to it; Linux `virtio_gpu` driver replaces `kernel/drm` once Mesa and the DRM tests pass on it, then delete `kernel/drm` | Step 13 (Mesa virgl + Venus) passes on the upstream driver | Smoke steps 12–13 on the shim driver | H7 shim, REV freeze | XL |
| GPU-2 | AMD `amdgpu` | amdgpu + display core through the shim, firmware loading from `/lib/firmware`, MMU notifiers, runtime PM; Mesa RADV | vkcube and a DXVK triangle on the lab card | `make test-hardware` greps | GPU-0, GPU-1 | XL |
| GPU-3 | Intel `i915`/`xe` | Through the shim, GuC/HuC firmware; Mesa ANV/iris | vkcube on a bare-metal Intel laptop | Hardware log check | GPU-1 | XL |
| GPU-4 | NVIDIA open kernel modules | Build `open-gpu-kernel-modules` against the shim (`nvidia`, `nvidia-modeset`, `nvidia-drm`, `nvidia-uvm`); NVIDIA userspace or Mesa NVK | vkcube; CUDA sample for the Server edition | Hardware log check | GPU-1 | XL |
| GPU-5 | Software rendering fallback | Mesa llvmpipe and lavapipe in the image; the desktop picks them when no GPU driver binds | Desktop and a DXVK triangle run with no GPU driver | Smoke boot with `-vga std` | H6 | S |

## Publication and press (owner, 2026-12-13)
The repository (GitHub, private today) goes public under GPL-2.0-only. Business revenue comes from services, not closed
code (ENT-10): signed builds and LTS updates, the management server, support, and the OcarinaOs trademark.

| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| PUB-1 | Clean public history | Publish as a fresh, squashed history (no private e-mail, no old secrets or large binaries in old commits); before that, scan the tree for secrets (gitleaks), large files and local settings; CREDITS.md and every licence file checked; trademark search for the name | Public repository with one clean initial commit; the scan reports nothing | gitleaks in CI | REV freeze over, all branches merged | S |
| PUB-2 | Nobody adds code without review | Branch protection on `main`: pull requests only, at least one approving review from the owner (CODEOWNERS), `make test` and `make analyze` in GitHub Actions (KVM runners) must pass, no force-push; DCO sign-off (or a CLA if dual licensing is wanted, owner decides); CONTRIBUTING.md with the code rules | A direct push and an unreviewed PR are both rejected | CI on every PR | PUB-1 | S |
| PUB-3 | Press launch | Launch when there is a story: the desktop on our own kernel running a Windows game on a real PC. Press kit: website, 2-minute demo video, screenshots of the mockup-faithful desktop, a one-page fact sheet (own kernel, Windows + Linux games, privacy alerts, elder-friendly, free for personal use, cheap Business edition, made in Hungary). Targets: Phoronix, LWN, The Register, Ars Technica, OSnews, Hacker News; Hungarian: HWSW, Prohardver, Telex | Articles published; the download and the issue tracker handle the traffic | — | PUB-2, U4 demo on real hardware (GPU-2) | M |

## Kernel gaps found 2026-12-13 (not tracked before; all approved by the owner)
Compared with what Linux 6.x and Windows 11 kernels offer. Order follows the gaming-first priority (roadmap "Priority").

| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| GAP-1 | IOMMU (Intel VT-d, AMD-Vi) | DMAR/IVRS tables, per-device DMA domains, DMA API maps through the IOMMU, Thunderbolt/PCIe hot-plug DMA protection; needed for safe GPU drivers and the GPU-0 lab | A device cannot DMA outside its buffers | QEMU `-device intel-iommu`, fault on a stray DMA | REV-15 | L |
| GAP-2 ✅ Done 2026-12-13 (worktree-agent-a1e2a679bd20abac5) | io_uring | Linux UAPI: submission/completion rings in shared memory, read/write/fsync/poll/accept/send/recv ops, SQPOLL off by default (no busy polling). Done: setup/enter/register (probe), nop, read, write, readv, writev, fsync, poll_add, poll_remove, accept, connect, send, recv, timeout, close; completions through wait queue hooks, no SQPOLL ([linux-abi.md](linux-abi.md#io_uring)) | Supported ops behave as on Linux | `OCARINA-ABI-IO-URING-OK` in step 6 (raw-syscall test in liburing's style, also passes on Linux 6.6) | REV-6 | L |
| GAP-3 | Sleep and hibernation | ACPI S3 suspend-to-RAM and S0ix (modern standby), S4 hibernation to swap (needs MEM-5 and a persistent swap key), device suspend/resume callbacks in every driver | Laptop sleeps and wakes with Wi-Fi, audio and display back | QEMU S3 (`system_wakeup` over QMP) | PWR-1, MEM-5 | XL |
| GAP-4 🟡 Partly done 2026-12-14 (worktree-agent-a8240ab2c34a0d594): schedutil on scheduler utilization (PELT-style, no governor timer), `intel_cpufreq` (HWP), `amd-pstate` (CPPC MSRs + `_CPC`), `cppc_cpufreq` (`_CPC` in memory, I/O or MSR registers), `acpi-cpufreq` (`_PSS`/`_PCT`/`_PPC`), ACPI thermal zones (`_TMP`, `_CRT` power-off, `_HOT` log, passive `_PSV`/`_PSL`/`_TC1`/`_TC2`/`_TSP` through cpufreq, fans through `_ACx`/`_ALx`, Notify 0x80-0x82, `_TZP` polling only), PROCHOT throttle interrupt, Linux `cpufreq/policy*`, `/sys/class/thermal` and `thermal_throttle` sysfs; QEMU tests with test SSDTs (steps 4, 10, 18). Covers the code of PWR-5 (merged with the HWP/CPPC energy preference by power source) and PWR-8. Remaining: bare-metal check of HWP, AMD CPPC, `IA32_PERF_CTL` and the throttle interrupt (docs/drivers/platform.md), `_PSD` SW_ALL shared policies, PCC `_CPC` registers, package thermal and HWP interrupts | CPU frequency and thermal | intel_pstate/amd-pstate (CPPC/HWP), schedutil-style governor fed by the scheduler, ACPI thermal zones, fan control, throttling notifications | Idle CPU drops to its lowest P-state; load raises it; no overheating | QEMU checks of the ACPI paths; bare-metal log in GPU-0 lab | H1 | L |
| GAP-5 | NUMA and hybrid CPUs | SRAT/SLIT, per-node page allocation, scheduler aware of Intel P/E cores (ITD/HFI) and AMD CCDs | Games stay on P-cores; memory allocated on the local node | QEMU `-numa` boot check | scheduler | M |
| GAP-6 | Thunderbolt / USB4 | USB4 router discovery, PCIe tunnelling, security levels with user approval | A Thunderbolt dock works after approval | Bare-metal | GAP-1 | L |
| GAP-7 ✅ Done 2026-12-13 (worktree-agent-a6e5015a59c73c38a): one `kernel_panic`, pstore with `efi_pstore` and `ramoops` in `/sys/fs/pstore`, `/proc/sysrq-trigger`, `kexec_load` + `reboot(2)` (smoke step 18, [crash-capture.md](crash-capture.md)); fast reboot into OcarinaOs and the crash kernel moved to GAP-9, livepatch to GAP-10 | Kernel crash capture and live update | pstore (EFI variables) for the last kernel log, kexec for fast reboot and crash kernel; livepatch later for LTS (Business) | A kernel panic log survives the reboot | QEMU forced panic, log read back | BOOT-2 | M |
| GAP-8 | More filesystems | Btrfs (snapshots for DESK-2 restore points) or XFS; read-write NTFS (ntfs3 through the shim or own) for dual boot | Restore points use Btrfs snapshots; NTFS files writable | Step 12 extensions | REV-9 | XL |
| PERIPH-1 | Printers (owner, 2026-12-14) | USB printer class (`usblp`-compatible `/dev/usb/lp*`), IPP-over-USB; network printers through CUPS in userspace (IPP Everywhere, driverless), mDNS discovery; Settings → Printers later (U-phase) | A USB and a network printer print a test page from CUPS | CUPS `ipptool` against `ippeveprinter`; USB printer on the lab PC | PWR-3, NET-5 | M |
| PERIPH-2 | Webcams (owner, 2026-12-14) | USB Video Class driver with the Linux V4L2 ABI (`/dev/video*`, `VIDIOC_*`, MMAP and DMABUF buffers, isochronous and bulk transfers), PipeWire camera portal in userspace; consent through PRIV-1 | `v4l2-ctl --stream-mmap` and a browser show the picture | QEMU has no UVC device: webcam passthrough on the lab PC, unit tests on recorded descriptors | PWR-3, xHCI isochronous | L |
| PERIPH-3 | USB audio and jack switching (owner, 2026-12-14) | USB Audio Class 1/2 (headsets, USB microphones, DACs) on the ALSA ABI; HDA jack detection (unsolicited responses) switching speakers and headphones, HDMI/DP audio (ELD, infoframes); PipeWire picks the default device | Plugging headphones mutes the speakers; a USB headset plays and records | QEMU `usb-audio` for UAC1; jack sense on the lab PC | REV-24, xHCI isochronous | M |
| WINE-1 ✅ Done 2026-12-14 (worktree-agent-a5710f5a0c090d444) | Wine stage 1: unmodified Wine runs a console program | `arch_prctl(ARCH_SET_GS/GET_GS)` with the GS base per thread (Wine keeps the TEB there); AF_UNIX `bind` creates an `S_IFSOCK` file and `connect` resolves it (the wineserver socket); `SCM_RIGHTS` files tied to their message, so a receive stops after it; clone3 `CLONE_CLEAR_SIGHAND` (glibc `posix_spawn` of wineserver) | Ubuntu Wine 9 `wine64` runs `hello.exe` and prints its line | step 22 `OCARINA-WINE-HELLO-OK`; step 6 `OCARINA-ABI-WINE` | — | M |
| WINE-2 | Wine stage 2: a full prefix and `cmd` | Run `wineboot --init` on a writable disk (registry, `system32` copies, `explorer`), then `wine64 cmd /c echo` (cmd imports user32, gdi32, win32u: needs the null display driver path); gaps Wine hit in stage 1 that fall back today: `statfs`/`fstatfs` (H5-3, ntdll and wineserver), `sendfile` (COMPAT-3, busybox `cp` of the prefix); `/dev/ntsync` and `futex_waitv` stay with COMPAT-4 | `wineboot --init` finishes and `cmd /c echo` prints | step 22 extension `OCARINA-WINE-CMD-OK` | WINE-1, H5-3 | M |
| CGROUP-1 ✅ Done 2026-12-14 (worktree-agent-a8961074dc03885cc) | Hierarchical CPU groups | A scheduling entity per group per CPU (Linux `sched_entity` with `my_q`), so a group's share is its `cpu.weight` whatever its thread count; today `thread_weight` only scales thread weights (docs/scheduler.md, "CPU groups") | Two groups of weight 100, one with 1 thread and one with 8 busy threads, share a CPU 1:1 | A step-6 area measuring both groups' `cpu.stat` usage | cgroup v2 core | M |
| CGROUP-2 | cgroup v2 for systemd | `statfs` with `CGROUP2_SUPER_MAGIC` and a `cgroup2` line in `/proc/self/mountinfo`, `cgroup.events` change notification (poll `POLLPRI` and inotify), `cgroup.freeze`, PSI `*.pressure` files, the io controller, cgroup namespaces, delegation checks, `rename` | systemd in a container boots with cgroup2 as PID 1 and tracks unit cgroups | Extend `OCARINA-ABI-CGROUP` | cgroup v2 core, D2 | L |
| GAP-9 | Fast reboot and crash kernel through kexec | A Limine-protocol purgatory so `kexec_file_load` (syscall 320) boots the OcarinaOs ELF and its modules: it builds the memory map, HHDM, framebuffer, RSDP, EFI system table, MP and module responses and enters the kernel at -2 GiB; bzImage loading for Linux kernels; `crashkernel=` reservation, `KEXEC_ON_CRASH` images loaded into it, `kernel_panic` jumps into the crash kernel after the pstore dump, `/proc/vmcore` there; `/sys/kernel/kexec_loaded` and `kexec_crash_loaded` | `reboot` through kexec boots OcarinaOs again without firmware; a panic boots the crash kernel, which saves `/proc/vmcore` | QEMU: kexec from the step-17 boot into the same kernel, then a crash-kernel boot | GAP-7 | L |
| GAP-10 | Kernel livepatch (LTS, Business edition) | Linux-style livepatch: patch modules replace functions through `ftrace`-like call sites (`-mfentry` / patchable function entries), per-thread consistency model, `/sys/kernel/livepatch/<patch>/enabled`; signed patches only | A security fix applies without a reboot and can be reverted | Step: load a patch that changes a `/proc` file's output, check it, disable it | GAP-7, module loading | XL |
| TEST-1 ✅ Done 2026-12-13 (worktree-agent-aa705c8a33cf00ce9) | Smoke test always ends a stuck QEMU, and runs in parallel (2 slots by `OCARINA_TEST_SLOTS`, exclusive lock for scheduler and GPU boots) | `boot_until` sends SIGTERM on timeout, then waits forever: a Venus QEMU stuck in a futex wait ignored it and held the test lock for 4 hours (2026-12-13). Escalate to SIGKILL after 10 s, and report the step as FAIL | A hung QEMU never blocks the lock longer than its timeout + 10 s | Test with a QEMU that ignores SIGTERM | — | S |

## Business use and NIS2 (owner, 2026-12-12; roadmap U9)
An operating system cannot be "NIS2 compliant" by itself: NIS2 binds the organisation. OcarinaOs must give a company
the technical controls that the Article 21(2) measures and Implementing Regulation (EU) 2024/2690 ask for (access
control, MFA, cryptography, logging for incident handling, backups for business continuity, secure updates for supply
chain and vulnerability handling), plus a document that maps each control to the measure it supports. The project
itself, as a software vendor in the EU, also falls under the Cyber Resilience Act (vulnerability handling, SBOM,
security updates for the support period): see ENT-9.

**Editions (owner, 2026-12-12).** Nothing here is mandatory. Setup asks "For personal use" or "For work or
organisation" (like Windows). Personal use is **free** and stays simple (one administrator account, no roles). The
Business edition is **paid, at a low price**. OcarinaOs is GPL-2.0-only, so the code itself cannot be locked behind a
licence key (anyone may rebuild and share it). What a company buys, as with Red Hat or SUSE: official signed builds
under the OcarinaOs Business name (trademark), guaranteed security updates for a fixed support period, the central
management server and console (ENT-6; a separate userspace program the owner may license separately if all of its
code is the owner's), support, and the NIS2/CRA documentation pack (ENT-9). Check the pricing and trademark plan with
a lawyer before launch.

| ID | Feature | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|-----------------------------|---------------------|-----------------|------------|------|
| ENT-1 **Critical** | Several user accounts per PC | Login screen with user list, fast user switching, per-user home and settings, per-user Wine prefixes, standard vs administrator accounts, guest account | Two users signed in at once cannot read each other's files | Scripted two-user boot, permission checks | SEC-8, SEC-9, PROC-1 | M |
| ENT-2 **Critical** | Roles and a policy service | A polkit-compatible authorization daemon (so unmodified Linux tools ask it); built-in roles Administrator, Standard user, Restricted user, plus **custom roles** built from permissions (install apps, remove apps, change network, change time, manage users, use USB storage, run unsigned programs…); assigned per user or group; elevation prompt asks for an administrator's credentials | A Standard user's request is refused or asks for admin credentials, according to the role | ABI/policy test with three roles | ENT-1 | M |
| ENT-3 **Critical** | App install and removal only for permitted roles | Package manager, Store, `.deb`, AppImage/Flatpak **and Windows installers through the Game Layer** check the "install apps" / "remove apps" permission; system-wide installs only with it; optional allow-list of approved apps (by publisher signature or hash); per-user installs can be turned off by policy | Without a system administrator nobody else can install or uninstall software; the Uninstall button is greyed out with an explanation | Smoke: a Standard user runs a Windows installer and gets refused | ENT-2, U4 | M |
| ENT-4 **Critical** | Audit log | Tamper-evident (hash-chained) log of sign-ins, elevations, installs, policy and user changes, USB storage use; local viewer; forwarding to a company SIEM via syslog (RFC 5424) over TLS | Each event above appears once with user, time and result | Grep the audit log after a scripted session | ENT-2, REL-2 | M |
| ENT-5 **Critical** | Full-disk encryption | LUKS2 (dm-crypt compatible) root and home, unlocked by TPM 2.0 + PIN, recovery key escrow to the directory (ENT-6) or printed | Disk unreadable without the key; boots with TPM+PIN | Install-test with encryption, offline read must fail | INST-1, BOOT-4 | L |
| ENT-6 | Company directory and central policies | Join Active Directory or LDAP/Kerberos (SSSD/Samba-compatible), domain sign-in, group-to-role mapping, policies pushed from a server (settings, allowed apps, USB, updates, **app permissions**: per app and per role the administrator sets Allow / Ask / Never for camera, microphone, screen capture, files, location, network and locks them so users cannot change them; owner, 2026-12-13), offline cached sign-in | A domain user signs in and gets the role of their AD group | Samba AD DC container in CI | ENT-2, NET-3, NET-4 | XL |
| ENT-7 | Multi-factor sign-in | FIDO2 security keys, TOTP and smart cards (PIV) for sign-in and elevation; policy can require MFA for administrators | Admin elevation needs the second factor when policy says so | Software FIDO2 token in QEMU | ENT-1, ENT-2 | M |
| ENT-8 | Updates and backup for business continuity | Managed update rings with deferral and reporting (INST-3 A/B images), file-history backup of homes to a network share with restore | A failed update rolls back; a deleted file is restored from backup | Scripted update + rollback; backup/restore test | INST-3, ENT-6 | M |
| ENT-9 | NIS2 and CRA documentation | `docs/security/nis2-mapping.md`: each Article 21(2) measure → OcarinaOs control and how to configure it; a published vulnerability disclosure policy and security-update support period; SBOM (SPDX) generated at build time | Mapping document reviewed against the directive text; SBOM produced by `make` | SBOM file exists and lists every CREDITS.md component | ENT-1..ENT-8 | S |
| ENT-10 **Critical** | Personal or work use choice | Setup page and Settings → System → Edition (see docs/ui-design.md); personal: one administrator, roles and policy service off (no idle cost); work: turns on ENT-1..ENT-8 features, asks for the organisation licence or a directory server; switching later needs no reinstall and keeps user data | A personal install has no policy daemon running; switching to work enables roles without reinstalling | Setup run in both modes; switch test | ENT-2, U6 | S |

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
| SEC-1 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac) | User register state cannot halt the kernel | `iretq` with a non-canonical RIP faults in ring 0 after `swapgs` and halts (`hal/cpu/syscall.asm:64-66`, `idt.c:72-89`). Reachable from `rt_sigreturn` (`signal.c:384`), unchecked `sa_handler` (`signal.c:200`), ELF `e_entry` (`elf_loader.c:117`), `CLONE_SETTLS` (`process_syscalls.c:63` → `wrmsr` in `sched.c:122`). `USER_SPACE_END` includes the last canonical page (`address_space.h:7`); `MAP_FIXED` at 0 allowed (`address_space.c:152`); unknown clone flags (namespaces) silently ignored | `user_register_state_valid()` before every return to ring 3 (SIGSEGV on failure); validate handler, restorer, entry (`-ENOEXEC`), TLS (`-EPERM`); `USER_SPACE_END=0x7FFFFFFFF000`; `mmap_min_addr` 64 KiB; clone/clone3 reject unsupported flags (`-EINVAL`) | No user input halts the kernel; each case returns Linux's error | `OCARINA-ABI-HARDENING-OK`: forked children try each attack, parent checks SIGSEGV/errno; no-exception grep still passes | — | S |
| SEC-2 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac); a pipe or socket read into an unmapped page still consumes the data (Linux does too for pipes) | `copy_from_user`/`copy_to_user` with fault recovery, SMAP | User pointers are dereferenced directly after a range check (`task.h:142`, `signal.c:346`, `system_syscalls.c:69`); a bad pointer kills the process mid-syscall and leaks (`signal.c:297`, `exec.c:153`); double reads (`socket_syscalls.c:439`) become exploitable with SMP; SMAP impossible | Assembly helpers + sorted exception table (binary search) returning `-EFAULT`; copy structures once, validate the copy; convert Linux, DRM, NT, Mach paths; CR4.SMAP with `stac`/`clac` only in the helpers | No direct user dereference outside the helpers; SMAP on; `read()` into an unmapped page returns `-EFAULT` | ABI area with bad/read-only/`PROT_NONE` pointers on read, write, sigprocmask, uname, sendmsg, execve; grep `[CPU] SMEP SMAP UMIP on` | SEC-1; before S1 | L |
| SEC-3 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac); UMIP emulates `sgdt`/`sidt`/`smsw` like Linux instead of SIGSEGV (the test checks the emulation and `str` → SIGSEGV); UEFI runtime calls switch to a separate identity page map until BOOT-3 | CPU protection bits, kernel page-table hygiene | No SMEP/UMIP (`main.c:182-188`); lower-half identity map copied into `kernel_pagemap` (`vmm.c:186-191`), no Limine base revision request; MMIO mapped executable and cacheable (`vmm.c:117-131`); kernel intermediate tables created with `VMM_USER` (`vmm.c:54`); `~0xFFF` masks keep NX in addresses (`vmm.c:43,82`) | SMEP, UMIP, CR0.WP; Limine base revision 3, drop lower half; MMIO NX + uncacheable; no `VMM_USER` for higher-half tables; `VMM_ADDRESS_MASK` everywhere | Kernel faults on executing user memory; no lower-half kernel entries; no W+X kernel pages (documented exceptions only) | Boot self-test prints `OCARINA-WX-OK`; ABI test: `sidt` from user raises SIGSEGV | — | S |
| SEC-4 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac, worktree-agent-a03bcbc9e8b9c0ced): SEC-2 helpers everywhere, per-process handle tables of `open_file_t` (array + free list), `ipc_bridge` deleted, one `process_release` teardown for every personality, unknown NT services/BSD calls/Mach traps fail, the register check on NT/Mach syscall return, user faults end the process instead of halting, loaders keep images in user space; markers `OCARINA-NT-SECURITY-OK`, `OCARINA-MACH-SECURITY-OK`, `OCARINA-FOREIGN-TEARDOWN-OK` | NT and Mach personalities: no arbitrary kernel read/write | `NtReadFile` writes to any address (`nt_syscalls.c:132`), unchecked `handle_ptr` (`:112`); `NtWriteFile`/`bsd_write` print kernel memory (`nt_syscalls.c:49`, `mach_syscall.c:35`); one global handle table (`ipc_bridge.c:4`); exit never frees the process; unknown Mach traps succeed (`mach_syscall.c:127`) | SEC-2 helpers on every pointer; per-process handle tables, delete `ipc_bridge`; shared process teardown; unknown traps fail | No NT/Mach call accepts a kernel address; exit frees all memory | `wintest.asm`/`mactest.asm` pass a kernel pointer, expect an error, print a marker | SEC-2, Q1 | M |
| SEC-5 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac) | Kernel CSPRNG, `/dev/urandom`, `/dev/random` | `getrandom` is xorshift seeded from `rdtsc` (`system_syscalls.c:50-71`); `AT_RANDOM` from an LCG (`elf_loader.c:193`), so glibc's stack canary and pointer guard are guessable; no `/dev/urandom` | ChaCha20 generator (like Linux `random.c`), RDSEED/RDRAND + interrupt jitter, reseeding, input from hardware RNGs (virtio-rng); `random_bytes()` kernel API; `getrandom` blocks until seeded, `GRND_NONBLOCK`/`GRND_INSECURE`; devfs nodes; `AT_RANDOM` from it. Replaces that item of H5-3 | `AT_RANDOM` differs between boots; RFC 8439 test vector matches | `OCARINA-RANDOM-KAT-OK` self-test; ABI test reads `/dev/urandom` (chi-square), compares `AT_RANDOM` parent vs child | — | M |
| SEC-6 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac) | User-space ASLR | Fixed PIE base, ld.so base (`exec.c:10-11`), stack top (`address_space.h:9`), mmap top (`address_space.c:136`), brk (`exec.c:180`) | Random per-exec bases (28 bits like Linux) for PIE, mmap, stack (+ sub-page offset), brk, interpreter; `personality(ADDR_NO_RANDOMIZE)` (Wine preloader); document layout in `linux-abi.md` | Two runs differ in all five bases; all ABI areas still pass | `OCARINA-ABI-ASLR-OK`: exec self twice, compare addresses | SEC-5 | M |
| SEC-7 **Critical** ✅ Done 2026-12-13 (worktree-agent-a55185351624c04ac); one global canary instead of per-CPU (threads migrate mid-function), the test is a kernel command line on the release build (smoke step 15), the boot and AP start stacks stay unguarded; NMI/#DF/#MC no longer take the kernel lock (B49) | Kernel stack guard pages, IST stacks, stack protector | 16 KiB stacks in the direct map with FXSAVE at the bottom, no guard (`process.c:33-35,92`); IST unused (`idt.c:97`, `gdt.c:38`) so overflow → triple fault; NMI/#MC can run on the user RSP; `-fno-stack-protector` (`Makefile:11`) | Stacks in a dedicated virtual range with unmapped guard pages, FXSAVE moved into `thread_t`; per-CPU IST stacks for #DF/NMI/#MC; `-fstack-protector-strong` with per-CPU canary seeded from SEC-5 (also for the Linux shim); `-ftrivial-auto-var-init=zero` | Deliberate overflow prints "kernel stack overflow" instead of a triple fault | Debug-build smoke variant greps `OCARINA-STACK-GUARD-OK`; corrupted canary prints `stack protector` | SEC-5, Q2; coordinate S1, S5 | M |
| SEC-8 **Critical** ✅ Done 2026-12-13 (worktree-agent-abe925f2dba197095): per-thread reference-counted credentials (`kernel/linux/credentials.c`), every set*id/groups/capability call and prctl with Linux semantics, permission checks on kill/setpgid/prlimit/sched, set-user-ID exec with `AT_SECURE`, `kernel/security/` deleted ([security.md](security.md#credentials-sec-8)) | Credentials and capabilities | Everything runs as uid 0 (`elf_loader.c:226`); `setuid` writes any value, `setres*`/`setgroups` are no-ops (`process_syscalls.c:113,206,346`); `kill` has no permission check (`signal.c:468`); `kernel/security/caps.c`, `perm.c` are dead code and `perm.c` draws GUI in the kernel | Reference-counted `credentials_t` (r/e/s/fs uid+gid, groups, capability sets), exact Linux semantics for set*id, `capget`/`capset`, `PR_SET_NO_NEW_PRIVS`, `PR_CAPBSET_*`; permission checks on kill/setpgid/prlimit/sched; `AT_*ID`, `AT_SECURE`; delete `kernel/security/` | After `setuid(1000)` the process can't regain root or signal root processes | `OCARINA-ABI-CREDENTIALS-OK` | PROC-1 | L |
| SEC-9 **Critical** ✅ Done 2026-12-14 (worktree-agent-abe925f2dba197095): VFS permission hook with the Linux policy in `kernel/linux/file_permissions.c` (walk, open, exec, create, delete with sticky rule, rename, chmod/chown, access with real IDs), ext4 stores mode and owner, device node groups, `/dev/shm` `01777` with creator-owned `0600` objects bounded to half of RAM (owner charging stays in PROC-3), no writable private device mappings, `SO_PEERCRED`/`SO_PASSCRED`/`SCM_CREDENTIALS` ([security.md](security.md#file-permissions-sec-9)) | File permission checks, device ownership, peer credentials | Vnode uid/gid never checked; exec ignores the x bit (`exec.c:122`); anyone opens `/dev/input/event*`, `/dev/fb0`, `/dev/dri/card0` (`devfs.c:323`); `/dev/shm` global pool of 16 with no size bound (`devfs.c:258`); `MAP_PRIVATE`+write of a device file maps real pages writable (`memory_syscalls.c:43`); no `SO_PEERCRED` | `vfs_permission()` with owner/group/other + `CAP_DAC_OVERRIDE`/`CAP_FOWNER` in open/exec/create/unlink/rename/chmod/chown/access; devfs modes (`0660`, input/render groups); device mappings shared only; bounded per-owner shm; `SO_PEERCRED`, `SO_PASSCRED`, `SCM_CREDENTIALS` | uid 1000 can't read a 0600 root file or open `/dev/input/event0`; `SO_PEERCRED` returns peer pid/uid/gid | `OCARINA-ABI-PERMISSIONS-OK` on ext4 and ramfs | SEC-8, SEC-2 | M |
| PROC-1 **Critical** ✅ Done 2026-12-13 (worktree-agent-abe925f2dba197095): `userspace/init`, services in `boot/services`, test autostart only on `ocarina-test.iso`, reparenting, subreaper, PID 1 protection, `reboot(2)`; the NT/Mach demo modules stay kernel-started because `execve` has no PE/Mach-O loader ([init.md](init.md)) | Init (PID 1), reparenting, service supervisor | Kernel starts every program (`main.c:96,142,328`); orphans get no parent, `getppid` returns 0 (`task.c:247`, `process_syscalls.c:200`); no restart of a crashed compositor; disk autostart runs with full privileges (`main.c:331`): an autorun hole | Static `/sbin/init` (`init=` cmdline): reaps orphans, starts services from `/etc/ocarina/services` with dependencies and restart backoff, sets up `/run` `/tmp`, shutdown on SIGTERM; kernel reparents to subreaper/PID 1, protects PID 1, `kill(-1)`; remove autostart, test script via a test-only `limine.conf`. Replaces those items of H5-3 and Q2 | Kernel launches only `/sbin/init`; killed compositor returns within 2 s; orphan sees `getppid()==1` | Grep `[init] started compositor`, `[init] restarted compositor`; ABI test for reparenting/subreaper | Q2 (SEC-8 later) | M |
| PROC-2 **Critical** 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): CPU-time clocks report per-thread and per-process runtime from the scheduler; remaining: getrusage, times, RSS, `/proc/<pid>`, `/proc/stat` | Per-process CPU/memory accounting, `/proc/<pid>` | `getrusage`/`wait4` rusage are zero (`process_syscalls.c:166,318`); CPU-time clocks return monotonic time (`time.c:98`); static `/proc/self/status`, no `/proc/<pid>` (`procfs.c:29`); `sysinfo` totalram=freeram | TSC-based user/system time per thread; RSS by type, faults, peak; `getrusage`, `times`, CPU-time clocks, `/proc/<pid>/{stat,statm,status,cmdline,comm,exe,fd}`, `/proc/meminfo`, `/proc/stat` generated on read | `getrusage` within one tick of measured time; `busybox ps`/`top` work | `OCARINA-ABI-ACCOUNTING-OK`; grep `ps` output | S8 (S3 helps) | M |
| PROC-3 **Critical** 🟡 Partly done 2026-12-12 (worktree-agent-aba9300f201a9e8be): the heap grows on demand and AF_UNIX sockets and `/dev/shm` objects are allocated per object (S5); remaining: everything else, including owner charging (the Windows handle table became per-process with SEC-4) | Resource limits, bounded kernel objects | `setrlimit` ignored (`system_syscalls.c:91`); unbounded threads/processes; fixed 8 MB heap, 16 KiB per pipe (`pipe.c:92`); global pools of 64 Unix sockets, 16 shm, 64 handles: one client can lock out the compositor | Per-process rlimits with soft/hard + `CAP_SYS_RESOURCE`; enforce NOFILE, NPROC, AS/DATA, STACK, CPU, FSIZE, SIGPENDING, MEMLOCK, NICE, RTPRIO; pools become dynamic, owner-charged objects | Fork bomb as uid 1000 hits `EAGAIN`, compositor stays responsive | `OCARINA-ABI-RLIMIT-OK` | PROC-2, SEC-8, S5 | M |
| PROC-4 **Critical** | Out-of-memory handling, OOM killer | Page-table allocation failure halts forever (`vmm.c:22-26`), reachable from user mmap/fork; fault-path OOM gives SIGSEGV (`address_space.c:265`) | Errors propagate from `vmm_map_page`; `oom_kill()` picks largest RSS adjusted by `oom_score_adj`, never PID 1, waits on a wait queue; emergency reserve; `[oom] killed pid N`; reclaim page cache first (after S6) | A runaway allocator is killed; system keeps running | Smoke boot with `-m 256M` runs a memory hog, greps `[oom] killed` and later markers | PROC-2 (S5 for the heap side) | M |
| PROC-5 **Critical** | Job control, controlling terminal, pseudo-terminals | SIGSTOP/TSTP/TTIN/TTOU treated as ignored (`signal.c:45`); `WUNTRACED` never reported; one global foreground group (`fd.c:72`); no `/dev/ptmx`, `/dev/pts` | Stopped state for thread groups, SIGCONT, `WUNTRACED`/`WCONTINUED`/`waitid`; pty driver with line discipline (canonical, echo, ISIG), termios ioctls, TIOCSCTTY/TIOCGPGRP/TIOCSPGRP/TIOCGPTN/TIOCSPTLCK, window size + SIGWINCH; session SIGHUP. Pty may be a separate ticket | `busybox sh` on a pty handles `&`, `fg`, `^Z`, `bg`, `^C` | `OCARINA-ABI-JOBCONTROL-OK` | PROC-1 | L |
| SEC-10 Can wait | CPU vulnerability mitigations, KASLR | Direct map of all RAM in every process, no KPTI (`vmm.c:94`); no `array_index_nospec` in dispatch (`syscall.c:34`), no `lfence` after `swapgs`; no retpoline/IBRS/`verw`; fixed kernel address | CPUID/ARCH_CAPABILITIES detection; KPTI with PCID; Spectre v1 barriers, retpoline flags, `verw`, `PR_SET_SPECULATION_CTRL`; `/sys/devices/system/cpu/vulnerabilities/*`; PIE kernel + Limine KASLR | KPTI active on `-cpu Skylake-Client`, status files correct | Extra boot greps `[CPU] KPTI on` | SEC-7, S1 | L |
| SEC-11 Can wait | seccomp-bpf, no_new_privs | Chrome sandbox, Flatpak, Steam runtime need it; U7 needs per-app syscall policy | `seccomp` strict/filter, cBPF verifier + interpreter, inherited ref-counted filters, all return actions, TSYNC; O(1) fast path without filters | libseccomp tests and Chrome's seccomp self-check pass | `OCARINA-ABI-SECCOMP-OK` | SEC-8, SEC-2 | L |
| SEC-12 Can wait | Namespaces (user, PID, mount, net, UTS, IPC) | Steam's pressure-vessel runtime (Proton games!) needs user + mount namespaces, so this is on the U3/U4 path; `linux_pid()` returns the global pid everywhere (`task.c:60`) | `struct pid` per namespace level; user namespace with uid/gid maps; per-process mount table, `pivot_root`/`chroot`/bind mounts; network namespaces; `unshare`, `setns`, `/proc/<pid>/ns/*` | `bwrap --unshare-all --ro-bind / / sh -c 'id; echo $$'` shows mapped uid and PID 1 | `OCARINA-ABI-NAMESPACES-OK` | PROC-6, SEC-8, SEC-9, PROC-1 | XL |
| PROC-6 Can wait | PID allocator, pidfd, parent-death signal | PIDs from an ever-growing counter truncated to int32 (`process.c:31`, `task.c:60`); no pidfd; no `PR_SET_PDEATHSIG`; linear lookups (`task.c:64`) | IDR-style allocator with `pid_max` and reuse, ref-counted `struct pid` (do with S8's PID hash); `pidfd_open`, `CLONE_PIDFD`, `pidfd_send_signal`, `waitid(P_PIDFD)`, pollable pidfd; `PR_SET_PDEATHSIG` | Polling a pidfd wakes on exit; PIDs wrap without collisions | `OCARINA-ABI-PIDFD-OK`; debug build with tiny `pid_max` | S8, PROC-1 | M |
| PROC-7 Can wait | ptrace, `process_vm_readv/writev`, core dumps | Crash reporters, gdb, strace, Wine debugging; fatal signals only print a serial line (`signal.c:214`) | ptrace attach/seize, peek/poke via SEC-2, registers, single-step, syscall stops, fork/exec events; Yama-style restriction; `process_vm_*`; ELF core dumps with `RLIMIT_CORE` | `strace busybox true` and gdb breakpoints work; non-parent uid 1000 gets `EPERM` | `OCARINA-ABI-PTRACE-OK` | PROC-5, SEC-8, SEC-2 | L |

Changes to earlier tickets: H5-3 loses "cryptographic getrandom" (→ SEC-5) and "init process" (→ PROC-1); Q2 loses
"zombie handling without init" (→ PROC-1) and coordinates kernel-stack allocation with SEC-7; S1 depends on SEC-2;
S5 also removes the fixed global pools that PROC-3 charges to owners (done for AF_UNIX sockets and `/dev/shm`; the Windows handle table became per-process with SEC-4).

Architectural risks found:
- Direct user-pointer dereferences in about 190 syscalls: every new syscall copies the pattern. Do SEC-2 before S1 and before the Chrome bring-up (U2).
- The global PID is used everywhere, but Proton games inside Steam's runtime need PID and user namespaces: add `struct pid` (PROC-6) early.
- Single-user design: the U7 permission prompts have nothing to enforce until SEC-8 and SEC-9 exist.
- Unbounded per-process kernel objects (no rlimits, no owner charging) still let one process exhaust RAM for everyone (PROC-3/PROC-4; S5 removed the fixed 8 MB heap and the socket/shm pools).
- No KPTI and guard-less kernel stacks in the direct map: design SEC-7 so SEC-10 fits later without redoing the entry paths.

## Audit: boot, power, reliability, installation (2026-12-12, read-only)
Overlaps merged: OOM handling is PROC-4 (this audit's REL-4 adds: compositor and init get `oom_score_adj=-1000`, test
`OCARINA-OOM-SURVIVED` in a 512 MiB VM). IST stacks and kernel-stack guard pages are SEC-7. The Limine base revision is
SEC-3 (BOOT-3 builds on it).

| ID | Feature | Why it matters (evidence) | Implementation requirements | Acceptance criteria | Automated tests | Depends on | Size |
|----|---------|---------------------------|-----------------------------|---------------------|-----------------|------------|------|
| BOOT-1 **Critical** ✅ Done 2026-12-13 (worktree-agent-ad321e0a3d8b5499a, one panic path with GAP-7: NMI stop `smp_stop_other_cpus`, pstore dump and `panic=N` in `kernel_panic`); a polled virtio-gpu flush for the panic screen is listed in docs/logging.md | Panic and fault diagnostics visible on real hardware | `exception_dispatch` prints 5 values then `cli; hlt` (`idt.c:72-88`): no registers, backtrace, symbols, thread; serial only, framebuffer mirror off (`main.c:168`), laptops have no serial port; ad hoc `for(;;) hlt` fatal paths (`main.c:172,193`, `vmm.c:21,126`); a user fault in a PE/Mach-O process halts the OS (`signal.c:283`) | One `kernel_panic()`; full trap frame + CR0/2/3/4, CPU, thread, PID; frame-pointer backtrace with an embedded sorted symbol table (second link pass); NMI IPI stops other CPUs; lock-free panic console that forces the framebuffer on; ring-3 faults in any personality kill only that process; fix stale "4 KiB stack" in `docs/drivers/platform.md:41` | Kernel NULL dereference prints `[PANIC]`, registers and `Call trace:` with names on serial and screen; faulting `wintest.exe` is killed, system keeps running | Extra boot writes `c` to `/proc/sysrq-trigger`; grep `[PANIC]`, `Call trace:`, a symbol; QMP `screendump` pixel check | SEC-7 (IST, guard pages); before HW | M |
| BOOT-2 **Critical** 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): the final `for(;;) sched_yield()` busy loop in `boot_flow.c` is gone and the countdown sleeps; remaining: everything else | Kernel command line, safe-mode and recovery entries | No executable-cmdline request (`limine_requests.c`); single entry in `boot/limine.conf`; 5 s kernel-drawn F2 countdown polling port 0x64 (`boot_flow.c:230-268`) then `for(;;) sched_yield()` (`:293`): breaks no-GUI-in-kernel and no-busy-wait | Parse `loglevel=`, `init=`, `nosmp`, `nomodeset`, `noshim`, `panic=`, `recovery`, `root=`; entries normal / safe (`nosmp nomodeset noshim`) / recovery (busybox shell on the framebuffer console); delete the countdown and F2; the boot thread exits | Boot about 5 s faster; `nosmp` prints `[SMP] disabled by command line`; recovery reaches a shell; no spinning kernel thread | QEMU boot per entry (test `limine.conf` `default_entry`), grep markers | — | M |
| BOOT-3 **Critical** 🟡 Partly done 2026-12-13 (worktree-agent-a6e5015a59c73c38a): variable calls (`GetVariable`, `GetNextVariableName`, `SetVariable`) go through one wrapper with a cached identity page map, CR3 switch, FXSAVE and a busy flag (GAP-7); remaining: EFI memory map, `SetVirtualAddressMap`, `QueryVariableInfo`, efivarfs, the keyboard-IRQ firmware-setup path and the "Restart to firmware settings" UI | Correct UEFI runtime services, efivarfs | `firmware_enter_setup` calls `SetVariable`/`ResetSystem` through a physical pointer from the keyboard IRQ under any CR3 (`firmware.c:91-117`, `kbd.c:53,89`); no EFI memory map; no serialization or FPU save; `firmware_shutdown` is dead code (`firmware.c:127`) | Request the EFI memory map; dedicated EFI page map (or `SetVirtualAddressMap` once); one wrapper: CR3 switch, FXSAVE, global lock, thread context only; `GetVariable`, `GetNextVariableName`, `QueryVariableInfo`; `/sys/firmware/efi/efivars`; wire `firmware_shutdown` into PWR-2 or delete it; **user-facing "Restart to firmware settings" (owner, 2026-12-12: fast SSD machines boot too quickly to press F2/Del)** in the power menu (Shift+Restart), Settings → Recovery and a CLI (`reboot --firmware-setup`), using `OsIndications` bit `EFI_OS_INDICATIONS_BOOT_TO_FW_UI`; offered only when `OsIndicationsSupported` has the bit, hidden on legacy BIOS | `efibootmgr -v` lists OVMF entries; `OsIndications` + reboot enters setup | UEFI boot with writable VARS copy runs static `efibootmgr`, grep `Boot0000` | SEC-3 | M |
| PWR-1 **Critical** ✅ Done 2026-12-14 (worktree-agent-a613092c742a04d15): fixed events and GPEs (power and sleep buttons as evdev `KEY_POWER`/`KEY_SLEEP`, `uacpi_finalize_gpe_initialization`), EC driver (ECDT or PNP0C09, GPE-driven transactions, `_Qxx` queries, `_GLK`; real-laptop check in the HW round), `_SRS` for disabled link devices with Linux penalties, Linux `_OSI` feature strings, AML work on its own thread pinned to CPU 0, step 20 QMP `system_powerdown`; the `_S5` scan goes with PWR-2. Earlier (worktree-agent-a187c41c07875b490): uACPI 7.0.0, namespace, `_PIC(1)`, SCI, sleepable mutexes/events, work queue, GSI polarity, `_PRT` | Port uACPI: AML, namespace, SCI, GPEs, fixed events, EC | No AML interpreter (`acpi.c:1`); `\_S5` found by byte scan (`acpi.c:251`); never enters ACPI mode properly; SCI never routed; no `_PRT`, `_PIC(1)`, `_OSI`, `_PTS`. Battery, lid, buttons, EC, thermal, `_CST`, `_CPC`, S3/s2idle, backlight, `_OSC` all wait on this | Port **uACPI** (MIT; ACPICA as fallback); kernel API on our primitives. Hidden prerequisite: **MMIO unmap + free-range allocator** (`vmm_map_mmio` is a bump allocator, `vmm.c:116`); sleepable mutexes/events, work queue, generic GSI routing with polarity (`io_apic.h:8`); `_PIC(1)`, `_OSI` like Windows 10/11; fixed events + GPEs; EC driver driven by its GPE; `_PRT` lookup for INTx; replace the `_S5` scan | `[ACPI] namespace loaded (N objects)`; SCI costs no idle CPU; QEMU power button raises an event | q35 boot + QMP `system_powerdown`, grep `[ACPI] power button` (EC needs real hardware) | Q3, Q5 | XL |
| PWR-2 **Critical** ✅ Done 2026-12-15 (worktree device-power; earlier worktree-agent-a613092c742a04d15, merged with GAP-7: one `reboot(2)` in `kernel/linux/reboot_syscalls.c`, `kexec` kept): `reboot(2)` with Linux magic, commands and errno; `system_power_down`: CPU 0, `network_shutdown` (DHCPRELEASE), `vfs_sync_all`, disk flush + NVMe `CC.SHN` + no I/O after, `_PTS(5)`, other CPUs stopped, ACPI S5 (uACPI, the `_S5` byte scan is gone) → EFI `ResetSystem` → halt; restart: reset register → 8042 → EFI → triple fault; power button → evdev `KEY_POWER`, kernel fallback (SIGTERM, 1 s, SIGKILL, power-off) when nobody reads it; step 6 init `SIGTERM` power-off (`reboot: Power down`) + FAT32 clean flag + `fsck.fat -n`, step 20 power button power-off; `reboot -f` checked by hand on pc, q35, UEFI. driver `shutdown` hooks on the PWR-3 model (`device_shutdown_all`: NICs, AHCI, NVMe, xHCI, HDA, then PCI bus-master clear; `[device] shutdown hooks ran for N devices` in step 20); power-off on real hardware in docs/hardware-test-checklist.md | Orderly shutdown and reboot | No `reboot(2)` (syscall 169); `acpi_power_off`/`acpi_reset` unreachable from userspace; nothing flushes or unmounts before S5, so FAT volumes corrupt | `reboot(2)` with Linux magic/commands; sequence: SIGTERM→SIGKILL via init, `sync` + unmount (REL-1; `vfs_sync_all()` already writes back and syncs every mount), driver `shutdown` hooks (NVMe CC.SHN, stop DMA/NICs), `_PTS(5)`, EFI `ResetSystem` → ACPI S5 → halt; reboot via FADT reset register then 8042; power button → userspace power key, kernel fallback | busybox `poweroff`/`reboot` work on pc, q35, UEFI; FAT32 dirty bit clear after power-off | Boot runs `poweroff -f`, QEMU exits without exception; host `dosfsck -n` on the image | REL-1, PWR-3, PROC-1 (BOOT-3 optional) | M |
| PWR-3 **Critical** 🟡 Partly done 2026-12-14 (worktree-agent-a888b931eb43e51e6): `kernel/device` driver model (bus/device/driver/class, ID tables, probe/remove, hot-plug lock, refcounts), PCI, virtio, USB and ACPI buses, every PCI and USB driver converted, PCI header/MSI/MSI-X save-restore with D3hot, reverse-order suspend through `/sys/power/pm_test` + `state`, sysfs for devices, buses, drivers, block and net classes; step 6 `OCARINA-DEVICE-POWER-CYCLE-OK` ([driver-model.md](drivers/driver-model.md)); 2026-12-15 (worktree device-power): driver `resume` for e1000, e1000e, igc, r8169, RTL8139, AHCI and NVMe (e1000 and NVMe really enter D3hot in QEMU; steps 6 and 20 check disk reads and pings after the cycle), the `shutdown` hook and `device_shutdown_all`, probes of NICs, AHCI, NVMe, HDA, virtio-blk and xHCI return `-errno` and the model logs attach failures, a system suspend flushes the disks and holds the block I/O lock, acpi bus drivers `battery`, `ac`, `thermal`, `video` bind the `/sys/class/{power_supply,thermal,backlight}` devices; remaining: runtime PM, the shim's `dev_pm_ops` mapping (the shim has its own device model, needs `third_party/linux` to build), `resume` for virtio, xHCI, HDA, USB class and display drivers, igc and r8169 resume only compiled (no QEMU model) | Driver model with power hooks, sysfs | No device/driver abstraction: drivers scan PCI once in fixed order from `kmain` (`pci.h:36-55`, `main.c:302-311`); no probe/remove/shutdown/suspend/resume, no PCI config save/restore, no `/sys`, no block nodes in devfs (`devfs.c:319`) | `device_t` tree + `driver_t` with ID tables and probe/remove/shutdown/suspend/resume/runtime PM; PCI, USB, ACPI bus matching; PCI config/BAR/MSI-X save-restore, D0/D3hot; reverse-order suspend; shim `dev_pm_ops` mapping; minimal sysfs (`/sys/devices`, `/sys/bus/pci/devices`, `/sys/class/{block,net,power_supply,backlight,thermal}`); `/dev/sdX`, `/dev/nvmeXnY`; convert all drivers | All drivers bind through the model; `ls /sys/bus/pci/devices` matches the scan; debug device suspend/resume keeps disk, network, display working | q35 boot: debug suspend/resume cycle, then sector read + ARP round trip | Q2; coordinate H7-2 and the graphics track's sysfs | L |
| PWR-4 **Critical** 🟡 Partly done 2026-12-14 (worktree-agent-a613092c742a04d15): ARAT check, tickless idle, event-driven services (S7); `_OSC`/`_PDC` capabilities, `_CST` idle driver (MWAIT, I/O C2, HLT fallback), next-timer-event governor with menu-style correction, `/sys/devices/system/cpu/cpuN/cpuidle` statistics (docs/scheduler.md, "Idle states"); remaining, needs real hardware: Intel per-model tables (`intel_idle`), `_LPI`, HPET broadcast for CPUs without ARAT, I/O C3 with bus-master control, PC8+ residency check | CPU idle with MWAIT C-states | Idle is `sti; hlt` only and the BSP rarely gets there (`kernel_services_thread` loop `main.c:149`, boot spin, 100 Hz tick); no package C-states → a fraction of Linux battery life | Idle driver with MWAIT hints (Intel per-model tables like `intel_idle`; `_CST`/`_LPI` elsewhere, HLT fallback); TEO/menu-style governor from the next timer event; ARAT check, else TSC-deadline or HPET broadcast; residency in `/sys/devices/system/cpu/cpuN/cpuidle` | Idle desktop under 1% busy per CPU over 10 s; C-state visible; PC8+ residency on real laptops | QEMU: busy-time and wake-up counts; residency on real hardware | S7, S3 (extend S3 with ARAT/broadcast), PWR-1 | M |
| PWR-5 **Critical** 🟡 Partly done 2026-12-14 (worktree-agent-a613092c742a04d15 and a8240ab2c34a0d594, one implementation in `hal/platform/cpu_frequency*.c`): Intel HWP and AMD CPPC in the schedutil framework of GAP-4 with `_CPC` and `_PSS`/`_PCT` fallbacks, energy preference by AC or battery (`cpu_frequency_power_source_changed`), `/sys/devices/system/cpu/cpufreq/policyN`; remaining: real-hardware check (turbo under load, low idle clock, preference change on unplug), shared-memory CPPC for Zen 2 without the MSRs, hybrid Intel kHz scaling | CPU frequency scaling | No P-state code at all: no turbo in games, high clocks on battery | Intel HWP via MSRs (can land before PWR-1); AMD `amd-pstate` via `_CPC`; `_PSS`/`_PCT` fallback; EPP by AC/battery; `/sys/devices/system/cpu/cpufreq` ABI; event driven, no governor tick | On Intel: HWP on, turbo under load, low idle clock, EPP changes on unplug | QEMU: `[CPUFREQ] no HWP/CPPC` graceful path; rest on real hardware | PWR-1, PWR-7, S1 | M |
| PWR-6 **Critical** 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): `system_timer_resynchronize()` for the clock after resume and the CPU offline/online design (docs/scheduler.md); device suspend and resume of seven drivers, the block I/O quiesce and the pm_test cycle exist (PWR-3); remaining: freezer, CPU state save, wake trampoline, `_PTS(3)`/`_WAK`, APs offline, LAPIC/IOAPIC/timer restore, s2idle, real S3 in QEMU (`PIIX4_PM.disable_s3=0`), resume for virtio, xHCI, HDA and display drivers | Suspend-to-RAM (S3) and s2idle | No suspend at all; many 2020+ laptops only have s2idle | Freeze userspace; device suspend (PWR-3); APs offline (extend S1 with CPU hotplug); `_PTS(3)`/`_TTS`; save CPU state (GDT, IDT, TSS, CRs, EFER, syscall MSRs, GS bases, PAT/MTRR, LAPIC, IOAPIC, timer); real-mode wake trampoline below 1 MiB in the FACS vector; restore, TSC resync, `_WAK`; s2idle: D3, LPS0 `_DSM`, deepest MWAIT, wake on GPE; `/sys/power/state`, `mem_sleep` | 20 suspend/resume cycles in a row with disk, network, display, USB working; lid-close suspend and SLP_S0 on real hardware | QEMU S3: `pc` + `-global PIIX4_PM.disable_s3=0`, q35 + `ICH9-LPC.disable_s3=0` + OVMF; QMP `query-status` → `system_wakeup`, grep `[PM] resumed` + disk marker | PWR-1, PWR-3, S1, S3 | XL |
| PWR-7 **Critical** 🟡 Partly done 2026-12-14 (worktree-agent-a613092c742a04d15): batteries (`_BIX`/`_BIF`, `_BST`, `_BTP`, Notify, 60 s re-read while discharging), AC (`_PSR`), `/sys/class/power_supply/{BAT0,AC}` in Linux layout and units, lid as evdev `SW_LID` with `EV_SW`/`EVIOCGSW`, orderly power-off at critical charge, step 20 test SSDT with `iasl` and `-acpitable`; 2026-12-15: `battery` and `ac` drivers on the acpi bus, `POWER_SUPPLY_*` uevent variables and `change` uevents on a state change (variables checked in step 20, the change event NOT VERIFIED: the test SSDT is static); remaining: real-laptop check (percent, charging state, lid, EC `_Qxx` path, change events with UPower) in the HW round | Laptop ACPI devices: battery, AC, lid, buttons | None exist: no low-battery shutdown, no lid action | ACPI drivers on PWR-1/PWR-3, event driven (`Notify`, EC `_Qxx`): battery PNP0C0A `_BIF`/`_BIX`/`_BST` (coarse ≥60 s re-read while discharging), AC ACPI0003 `_PSR`, lid PNP0C0D, buttons; `/sys/class/power_supply/{BAT0,AC}`; evdev `KEY_POWER`, `KEY_SLEEP`, `SW_LID`; kernel emergency action at critical battery | Correct battery % and charging state, lid events, power key on a real laptop | QEMU: test SSDT (`iasl`) via `-acpitable` with static battery/AC/lid, grep `/sys/class/power_supply/BAT0/capacity`; `system_powerdown` | PWR-1, PWR-3 | L |
| REL-1 **Critical** ✅ Done 2026-12-15 (installer; earlier worktree-agent-a4b16f223529a0b93): flush in every disk driver (ATA, AHCI, NVMe with VWC, virtio-blk, USB SYNCHRONIZE CACHE), FAT ordering + dirty bit, ext4/exFAT/FAT `sync` op behind `fsync`/`fdatasync`/`syncfs`/`sync`, step 12 kills QEMU after `fsync` and checks the image; the clean state after an orderly power-off (PWR-2 `vfs_sync_all`) is checked for FAT32 in step 6 and for ext4 in step 23 (`Filesystem state: clean`, no `needs_recovery`, host `e2fsck -fn`); FUA stays an optional, unbuilt extra | Block cache flush, real `fsync`/`sync` | No flush in `block_device_t` (`block.h:13-22`), no FLUSH/NVMe Flush in any driver; `sync` is a no-op (`file_syscalls.c:623`), `fsync` only validates the fd (`:645`): data lost on power-off | `flush` (+ optional FUA): AHCI 0xEA, ATA 0xE7, NVMe Flush when VWC, virtio-blk `T_FLUSH`; FAT write ordering + dirty bit; `fsync`/`fdatasync`/`sync`/`syncfs` → filesystem sync + device flush | Data written before "fsync done" survives `kill -9` of QEMU; dirty bit set after kill, clear after poweroff | Two boots on one FAT image with `cache=writeback`, first killed | — (coordinate with the filesystem track) | M |
| REL-2 **Critical** 🟡 Partly done 2026-12-13 (worktree-agent-a6e5015a59c73c38a): a 16 KiB lock-free console ring that the panic dump reads (`kernel/core/kernel_log.c`); remaining: levels, timestamps, the drained console sinks, `/dev/kmsg`, `syslog(2)`, `dmesg` | Kernel log ring, log levels, `/dev/kmsg`, `syslog(2)` | Every message is a synchronous `serial_puts` at 38400 baud busy-waiting per character (`serial.c:19,27`), about 260 µs per char in hot and IRQ paths; no levels, timestamps, buffer; no `dmesg` | `log_write(level, …)` into one MPSC ring (64–128 KiB static) with seq/timestamp/level/CPU; console sinks (serial 115200, framebuffer) drained by a worker woken via a wait queue; panic synchronous; `/dev/kmsg` Linux format, `syslog(2)` actions 2,3,4,9,10; route `serial_puts` and the shim's `printk` | `busybox dmesg` shows timestamped boot log; no serial busy-wait outside panic | Step 6 runs `dmesg \| grep "All subsystems ready"` | — | M |
| REL-3 **Critical** 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): empty per-CPU machine-check hook in `cpu_initialize_current`; remaining: CR4.MCE, MCA banks, CMCI, #MC and NMI handlers | Machine-check and NMI handling | CR4.MCE never set (`main.c:181`): a machine check silently shuts the CPU down; no MCA banks, no CMCI; NMI and #MC in user mode become SIGSEGV for an innocent process (`signal.c:277`) | Per CPU: CR4.MCE, `MCG_CAP`, enable banks, clear stale status, CMCI via LAPIC; #MC handler on IST (log, panic on uncorrectable); NMI dispatcher (watchdog, panic stop, unknown NMI); exclude vectors 2 and 18 from signal mapping | Corrected error logged and system continues; fatal error shows a panic; NMI kills no process | HMP `mce …` (corrected and fatal) and `nmi`, grep `[MCE]`, `[NMI]` | BOOT-1, SEC-7 | M |
| INST-1 **Critical** 🟡 Partly done 2026-12-15 (installer): `/sbin/ocarina-install` (GPT, FAT32 ESP with Limine `BOOTX64.EFI`, ext4 root, tree copy; no libc, no external tools), `mount(2)`, `root=PARTUUID=` root switch, unattended start from `ocarina.install=` on the boot entry, `/proc/cmdline`; smoke step 23 installs on virtio-blk, NVMe and 4Kn NVMe (QEMU, UEFI), boots from the disk alone and checks it with host `sgdisk`, `fsck.fat`, `e2fsck`, `debugfs`; steps for a real PC in [hardware-test-checklist.md](hardware-test-checklist.md) (not run on hardware). Remaining: BIOS boot (`limine bios-install`), swap partition, boot entry through efivarfs (BOOT-3), install beside an existing OS (shrink NTFS/ext4, reuse its ESP, dual-boot entry), the OOBE disk page and manual partitioning (UI phase), ESP at `/boot/efi`, `umount`, a shell in the installed system ([installer.md](installer.md)) | Installer: GPT layout, ESP, persistent root | Root is ramfs from boot modules (`main.c:233-292`): nothing persists; whole-disk `sd`/`vd` mounts only (`disk_mount.c:14-40`); no block nodes; ISO only, no `BOOTX64.EFI` for a disk ESP, `disk.img` unused (`Makefile:358`) | Reuse unmodified `sgdisk`/`sfdisk`, `mkfs.fat`, `mkfs.ext4`, `efibootmgr` through the ABI (needs block nodes, `BLKGETSIZE64`/`BLKSSZGET`/`BLKRRPART`, partition rescan); ESP (FAT32 + Limine) + ext4 root + optional swap; boot entry via efivarfs; `root=` switches from ramfs; boot modules become files; OOBE disk step (docs/ui-design.md → Disk page): pick the target disk, **install beside an existing OS by default** (shrink NTFS with `ntfsresize`, ext4 with `resize2fs`, reuse the existing ESP, add the other OS to the Limine menu), never touch disks the user did not pick, erase only after an explicit confirmation, manual partitioning with create/delete/resize/format | Install to `disk.img` from the ISO (UEFI and BIOS), boot from the disk alone, reach the compositor with root on ext4; a dual-boot install beside an NTFS partition keeps its files and both boot entries work | Scripted non-interactive install boot, then a second boot without `-cdrom`; grep `[VFS] root on sda2`, `[comp] listening` | H5-2 (extend with `BLKRRPART`, `/dev/sdXN`, NVMe namespaces), BOOT-2, BOOT-3, PWR-3, REL-1 | XL |
| INST-2 **Critical** 🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): empty per-CPU microcode hook in `cpu_initialize_current` runs on every CPU before it schedules; remaining: firmware files and the microcode loader | Firmware files and microcode | `request_firmware` reads `/lib/firmware`, which is never created (`firmware.c:12-41`, `main.c:245`); linux-firmware ships `.zst`/`.xz`; amdgpu, i915 GuC/HuC/DMC, iwlwifi, Bluetooth need firmware; no early microcode update | `/lib/firmware` on disk (INST-1), Limine `fw:<path>` modules until then; try `.zst`, `.xz`, plain (in-kernel zstd, GPL-compatible); firmware packages split per vendor; early microcode module applied on every CPU before SMP and after resume; later fwupd/LVFS capsules | `request_firmware` loads a `.zst` blob; `[UCODE] revision X -> Y` on real hardware | Shim boot loads a compressed test firmware and checks its checksum | INST-1 (module path independent) | M |
| BOOT-4 Can wait | Secure Boot chain, TPM measured boot (U5) | No `#blake2b` hashes in `limine.conf`, unsigned EFI binary: won't boot with Secure Boot on; no TPM driver or PCR measurements (needed for anti-cheat attestation) | Hash kernel + modules, `limine enroll-config`, sign (shim + MOK or own `db` key); TPM 2.0 CRB/TIS via the `TPM2` table; TCG event log, PCR extends (PCR 8/9 conventions), `/dev/tpm0`, `/dev/tpmrm0`; lockdown under Secure Boot | Boots under enforcing OVMF Secure Boot, modified module refused; `tpm2_pcrread` shows PCRs | OVMF secboot + `q35,smm=on` + enrolled VARS; swtpm + `tpm-crb` | BOOT-3, INST-1 | L |
| INST-3 Can wait | Atomic A/B updates, boot counting, rollback | No update mechanism; one boot entry: a bad update bricks the machine | Two read-only system slots + writable `/home`, `/var`; updater writes the inactive slot, verifies a signature, switches default; boot counting on the ESP, userspace marks good (like `systemd-bless-boot`); check Limine for boot-next first, else write-then-rename of an included file (needs FAT rename) | Broken slot rolls back automatically after N tries | QEMU with `panic=1` reboots: three failures then `[BOOT] slot B` | INST-1, BOOT-1, BOOT-2, BOOT-4 | L |
| REL-5 Can wait 🟡 Partly done 2026-12-13 (worktree-agent-a6e5015a59c73c38a): EFI variables and ramoops backends, `/sys/fs/pstore/*`, `[pstore] previous boot crashed`, `panic=<s>` (GAP-7); remaining: the ACPI ERST backend and its `-device acpi-erst` test | Persistent crash logs (pstore), reboot after panic | Panic halts forever and its log is lost | On panic write ring tail + dump to ACPI ERST, EFI variables or ramoops; next boot exposes `/sys/fs/pstore/*`, prints `[pstore] previous boot crashed`; `panic=<s>` reboots | Crash log from boot N readable in boot N+1 | QEMU `-device acpi-erst` with file-backed memory across two boots | BOOT-1, REL-2 | M |
| REL-6 Can wait | Watchdogs: soft/hard lockup, hung task, hardware | No watchdog: an interrupts-off loop hangs forever | Soft lockup check from timer events; hard lockup via PMU NMI or cross-CPU heartbeat; hung-task report after 120 s; iTCO and i6300esb as `/dev/watchdog`, pinged by init; no periodic thread | Deliberate `cli; jmp .` is reported and reboots; userspace ping keeps it alive | q35 `-device i6300esb -action watchdog=poweroff`, expect QEMU exit after the hang | REL-3, S1, PROC-1 | M |
| REL-7 Can wait | PCIe AER, firmware-first errors (APEI) | AER capability never parsed, no HEST/GHES, no `_OSC` (so no native AER, hotplug, ASPM) | `_OSC` negotiation; AER on root ports with MSI handler, link reset/recovery through driver callbacks; GHES as HEST requests | Correctable error logged; uncorrectable resets the link and the driver recovers | HMP `pcie_aer_inject_error` behind `pcie-root-port` | PWR-1, PWR-3, REL-2 | M |
| PWR-8 Can wait | Thermal zones and events | No thermal code: no passive cooling, no orderly `_CRT` shutdown, no LAPIC thermal LVT | ACPI `_TMP`, `_CRT`, `_HOT`, `_PSV`, `_ACx` (poll only if `_TZP` asks); package/core thermal MSRs + LAPIC interrupt; passive cooling clamps cpufreq; `_CRT` → PWR-2; `/sys/class/thermal` | Zone above `_CRT` triggers orderly power-off with a log line | Test SSDT with `_TMP > _CRT`, expect `[THERMAL] critical` and QEMU exit | PWR-1, PWR-2, PWR-5 | M |
| PWR-9 Can wait 🟡 Partly done 2026-12-15 (worktree device-power): ACPI video (`LNXVIDEO` outputs with `_BCL`/`_BCM`/`_BQC`) on the acpi bus, `/sys/class/backlight/acpi_videoN`, brightness keys from Notify 0x86/0x87, brightness restored on resume, step 20 `OCARINA-BACKLIGHT`; remaining: native GPU backlights through the shim (H7-2), output switch keys and `_DOS`, real-laptop check | Backlight | No brightness control | ACPI video LNXVIDEO (`_BCL`/`_BCM`/`_BQC`, hotkeys → evdev brightness keys); native GPU backlight via the shim, preferred like Linux; `/sys/class/backlight`; restore on resume | Brightness changes via sysfs and hotkeys on a real laptop | Test SSDT with LNXVIDEO `_BCM` storing into a Name, read back | PWR-1, PWR-3, H7-2 | S |

Changes to earlier tickets: S1 also gets CPU offline/online plus per-CPU microcode, MCA banks and LAPIC LVT setup; S3 also
gets the ARAT check, TSC-deadline/HPET broadcast for deep C-states and clock resync after resume; H5-2 also gets
`BLKRRPART`, `/dev/sdXN` nodes and NVMe namespaces as mount sources; PROC-1 (init) runs the shutdown sequence and pings
`/dev/watchdog`.

Architectural risks found:
- One gate for every laptop feature: the AML interpreter (PWR-1), which itself needs MMIO unmap, sleepable locks, a work queue and generic GSI routing.
- No driver model: suspend, hotplug, runtime PM, sysfs and the shim's `dev_pm_ops` (required by amdgpu/i915) need PWR-3; do it before H7-2 brings big drivers in on the old pattern.
- Nothing persists: firmware, logs, updates, installs and crash dumps all need a disk root (INST-1).
- Polling defeats power work: C-states and P-states give nothing until S7, S3 and BOOT-2 remove the spinning.
- Single-CPU assumptions (`gdt_set_tss_rsp0` only on CPU 0, global `current`): design CPU hotplug into S1 now.
- Silent failures and data loss on real hardware unless BOOT-1, REL-1 and REL-2 land before the HW round.

## Audit: filesystems, networking, graphics/input, compatibility (2026-12-12, read-only, verified at `ab0e852`)
Overlaps with the other audits: FS-2 is covered by SEC-8 + SEC-9 (use FS-2's extra points: `EROFS` on read-only mounts, persisting chmod/chown, `fchown`); FS-4 extends REL-1 (unlink-while-open on FAT, FAT rename, FSInfo, `msync`); COMPAT-5 is SEC-11 + SEC-12 + PROC-7 (mount/bind mounts/tmpfs/`pivot_root` go into SEC-12); NET-5 shares the netlink socket core with the Wi-Fi track's generic netlink (one core, two families); the `/dev/urandom` part of the H5-3 extension is SEC-5.
### Critical blockers

#### FS-1 ✅ Done 2026-12-12 (worktree-agent-a4b16f223529a0b93) Make the on-disk parsers safe against corrupt or hostile disks  [Critical]  Complexity: M
- **Why it matters:** a corrupt or crafted USB stick or disk image can hang or crash the kernel:
  - ext2: `block_size = 1024 << s_log_block_size` is never range-checked, so a large shift is undefined behaviour and the allocation is huge (`kernel/vfs/ext2.c:337`). `descriptor_size` is not checked either (`ext2.c:343`).
  - ext2 extent walk: the entry count is not limited by `eh_max` or by the block size, so it reads past the buffer. The depth loop has no bound, so an index block that points to itself loops forever (`ext2.c:152-177`).
  - ext2 directories: `name_length` is never compared with `rec_len`, so up to 255 bytes are read past the end of the block (`ext2.c:254-265`). Inode numbers are not checked against `s_inodes_count`.
  - FAT: the mount never checks that the FAT region covers `cluster_count + 2` entries (`fat.c:658-680`). `fat_set` can then write FAT entries into the second FAT copy, the root directory or file data.
  - FAT: `free_chain` loops forever on a cyclic chain (`fat.c:170-176`). An I/O error in `fat_get` returns end-of-chain (`fat.c:120`), so the file is silently truncated. `free_chain` ignores write errors.
- **Implementation requirements:**
  - Validate every superblock and BPB field against the spec: log block size from 0 to 6, descriptor size a power of two from 32 to block size, inode size a power of two up to block size, and FAT size large enough for the cluster count.
  - ext2: limit extent entries by `eh_max` and by the block size, require depth to drop by one per level (at most 5 levels), and check `name_len + 8 <= rec_len`.
  - FAT: stop chain walks after `cluster_count` steps.
  - Pass I/O errors up as `-EIO` and never treat them as end of data.
  - Try the ext2 backup superblock when the primary one is bad.
  - Mark a corrupt filesystem read-only (Linux `errors=remount-ro` behaviour) and log one line.
- **Acceptance criteria:** none of the corrupted images below hangs, faults or causes a write to the device. Reads return `-EIO`. Clean images behave as they do today.
- **Automated tests:** `make_linux_disks.sh` builds a set of corrupted images with `debugfs` or `dd` patches: an extent tree that loops, `rec_len` and `name_len` that overflow, a huge `s_log_block_size`, a FAT size that is too small, a cyclic FAT chain. Smoke step 6 attaches them and expects `[ext2] ... rejected` / `[FAT] ... rejected` lines and the boot to finish. `linux_abi_test` reading a cyclic file gets `EIO`.
- **Dependencies:** none.

#### FS-2 Real POSIX permissions and a complete credential model  [Critical]  Complexity: L
- **Why it matters:**
  - Nothing is checked. `faccessat2` ignores `mode` (`kernel/linux/file_syscalls.c:363-368`). `open`, `unlink`, `exec` and `create` never compare uid or gid with the file mode.
  - A process has only `uid` and `gid` (`kernel/linux/task.h:54`). There is no effective, saved or filesystem uid, no supplementary groups and no capabilities.
  - `chmod` and `chown` change only the in-memory vnode, succeed even on read-only ext4 (they should fail with `EROFS`) and are lost on reboot (`file_syscalls.c:575,583,593`). `fchown` is a no-op (`file_syscalls.c:662`).
  - Permission prompts (U7), multi-user setups, the sandboxes in COMPAT-5 and `SO_PEERCRED` in COMPAT-6 all need this model first.
- **Implementation requirements:**
  - Add a `credentials_t` shared by reference and copied on change: real, effective, saved and filesystem uid and gid, a group list and capability sets (effective, permitted, inheritable, bounding).
  - Make `set*uid`, `set*gid`, `setgroups` and `setfs*` follow Linux rules. Add `capget` and `capset`.
  - Add one helper, `vfs_permission(vnode, credentials, MAY_READ/WRITE/EXEC)`, that applies owner, group and other bits plus `CAP_DAC_OVERRIDE` and `CAP_DAC_READ_SEARCH`, including search permission on every directory walked in a path. Call it from open, exec, create, unlink, rename and `access`.
  - Apply the sticky bit and setuid/setgid on exec.
  - Add a vnode `setattr` operation so mode, owner and times persist (ext4 once H5-2 lands). FAT uses `uid=`/`gid=`/`umask=` mount options, as Linux vfat does. Read-only mounts return `EROFS`.
  - Ship `/etc/passwd` and `/etc/group`.
- **Acceptance criteria:**
  - A process with uid 1000 cannot open a 0600 root file (`EACCES`).
  - `access(W_OK)` respects the mode bits.
  - `chmod` on ext4 returns `EROFS`.
  - `setresuid` drops privileges and the drop cannot be undone.
- **Automated tests:** a new `OCARINA-ABI-PERMISSIONS` area in `linux_abi_test.c` that forks, calls `setresuid(1000)` and checks open, unlink, exec and access on prepared files.
- **Dependencies:** none. This makes the uid model concrete for U7.

#### FS-3 ✅ Done 2026-12-12 (worktree-agent-a4b16f223529a0b93) File locking: `flock`, POSIX record locks and open-file-description (OFD) locks  [Critical]  Complexity: M
- **Why it matters:**
  - `F_GETLK` always reports unlocked, and `F_SETLK`/`F_SETLKW` always succeed (`file_syscalls.c:218-224`).
  - `flock` is a no-op (`file_syscalls.c:644`).
  - `F_OFD_*` returns `EINVAL`.
  - Programs that rely on locks will corrupt data without any error: wineserver (`NtLockFile`), SQLite (Steam, Chrome, Firefox), dpkg lock files (U2) and single-instance apps such as Steam.
- **Implementation requirements:**
  - Keep a lock list per inode, with owner identity matching Linux:
    - POSIX locks belong to the process and are dropped on any `close` of that file.
    - OFD and `flock` locks belong to the open file description.
  - Merge and split byte ranges.
  - `F_SETLKW` and blocking `flock` sleep on a per-inode wait queue, are interruptible (`EINTR` / `ERESTARTSYS`) and detect deadlock (`EDEADLK`) on the POSIX wait-for graph.
  - Release locks on close and on exit.
  - Locks must be keyed by a stable inode identity, which needs the VFS refcount work in Q2.
- **Acceptance criteria:**
  - A second process sees the first process's lock through `F_GETLK` with the correct pid.
  - `F_SETLKW` blocks until the holder exits.
  - `flock(LOCK_EX | LOCK_NB)` returns `EWOULDBLOCK`.
  - An AB/BA lock order returns `EDEADLK`.
  - No leaks after 200 lock/unlock cycles (Q1).
- **Automated tests:** `OCARINA-ABI-LOCKS` with fork and pipe synchronisation on ext4, FAT and tmpfs files.
- **Dependencies:** Q2 (vnode refcount and identity).

#### FS-4 ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de): `vfs_sync_all()` writes back dirty mapped pages and syncs every mount (the firmware-setup reboot calls it; PWR-2 must call it before `reboot(2)` and power-off), `msync` writes back shared ext4/FAT/exFAT mappings, `OCARINA-ABI-DURABILITY` area in step 6 (earlier: 🟡 2026-12-12 (worktree-agent-a4b16f223529a0b93): flush callbacks, `sync` vnode op, orphans on ext4/FAT/exFAT, FAT rename, dirty bit, FSInfo, write ordering, step-12 kill test)  Durability: device cache flush, `fsync`, unlink-while-open and FAT consistency  [Critical]  Complexity: M
- **Why it matters:**
  - `fsync`, `fdatasync`, `sync` and `msync` are no-ops (`file_syscalls.c:623,645-646`, `memory_syscalls.c:155`).
  - The block layer has no flush operation (`kernel/block/block.h:13-22`), so data left in the drive's write cache is lost on power failure.
  - FAT `unlink` frees the cluster chain even while the file is still open (`fat.c:629-632`). Open descriptors then read and write clusters that another file may already own, which corrupts data across files.
  - FAT has no `rename` (`fat_ops`, `fat.c:636-639`), so atomic saves (write a temp file, then rename) fail. There is no dirty-volume bit (FAT32 `FAT[1]` bit 27) and FSInfo is ignored.
  - Every write rewrites the whole cluster and the directory entry (`fat.c:219-224,419-423`).
- **Implementation requirements:**
  - Add a `flush` callback to `block_device` and implement it in every disk driver: ATA `FLUSH CACHE EXT`, NVMe Flush, `VIRTIO_BLK_T_FLUSH`, and SCSI `SYNCHRONIZE CACHE` for USB storage.
  - Add a vnode `fsync` operation. `fsync`, `fdatasync`, `syncfs` and `sync` write back and then flush.
  - Support orphan inodes: unlink removes only the name, and the clusters or blocks are freed on the last close.
  - FAT:
    - Implement `rename`: same-directory and cross-directory moves, with the `..` entry rewritten for directories.
    - Set the dirty bit at mount and clear it at clean unmount or `sync`. Warn when mounting a dirty volume.
    - Read and update FSInfo.
    - Order writes as data, then FAT, then directory entry.
  - Flush all mounts at shutdown and reboot.
- **Acceptance criteria:**
  - Unlinking an open FAT file and then writing 1 MiB to another file leaves the first descriptor's data intact.
  - `rename` replaces the target atomically.
  - After `fsync` and a QEMU hard kill (`-no-shutdown` + `quit`), the data is in the image (checked with host `mtools`).
- **Automated tests:** an `OCARINA-ABI-DURABILITY` area, plus a smoke step that kills QEMU after `fsync` and checks the FAT image on the host with `fsck.vfat -n` and `mtype`.
- **Dependencies:** Q2 (vnode refcount for orphans).

#### NET-1 ✅ Done 2026-12-13 (worktree-agent-a67fbc12505a44171) — Harden IPv4 input; add ICMP, loopback and a non-blocking ARP cache  [Critical]  Complexity: M
- **Why it matters:**
  - `ip4_rx` never checks `ntohs(ip->len) <= len` (`kernel/net/core/net.c:219-230`). A remote host can make the stack read up to 64 KiB past the 2 KiB receive buffer. That data flows into UDP or TCP payloads, so kernel memory leaks to the network.
  - The DHCP option parser reads past the end of the packet (`net.c:324-331`).
  - The IP header checksum is not verified. There is no ICMP (no echo, no destination-unreachable, no fragmentation-needed / path MTU) and no fragment reassembly.
  - There is no loopback. 127.0.0.1 is sent to the gateway through ARP (`net.c:237-242`) and received packets are dropped unless addressed to `g_my_ip` (`net.c:223`). Yet `/etc/hosts` maps `localhost` (`kernel/core/main.c:261`).
  - `arp_resolve` spins on `pause` inside the syscall path (`net.c:175-181`), which breaks rule 5. ARP entries never expire.
- **Implementation requirements:**
  - Validate lengths and checksums at every layer.
  - Add a `lo` interface (127.0.0.0/8) that hands packets back through a deferred queue (no recursion).
  - Add ICMP echo reply, destination-unreachable for closed UDP ports, and handling of fragmentation-needed for path MTU (RFC 1191).
  - Reassemble fragments (RFC 815) with a 30 s timeout and a total memory cap.
  - Replace the spin with a neighbour cache (RFC 1122/4861 style states: incomplete, reachable, stale), a per-entry queue of pending packets, and retries driven by timers instead of spinning.
  - Accept subnet broadcast.
- **Acceptance criteria:**
  - Crafted oversized or truncated frames are dropped and counted.
  - `ping 127.0.0.1` and pinging the guest from the host work.
  - No `pause` loops remain in `kernel/net`.
- **Automated tests:**
  - A kernel self-test feeds a table of malformed frames to `network_interface_receive` and expects `[net] self-test malformed frames dropped`.
  - `linux_abi_test` opens a raw ICMP socket or a TCP connection to 127.0.0.1 (after NET-3).
  - busybox `ping -c1 10.0.2.2` in smoke step 6 with `-netdev user`.
- **Dependencies:** none. S7 later replaces polling with receive interrupts.

#### NET-2 ✅ Done 2026-12-13 (worktree-agent-a67fbc12505a44171) — UDP sockets  [Critical]  Complexity: M
- **Why it matters:**
  - `socket(AF_INET, SOCK_DGRAM)` is accepted (`kernel/linux/socket_syscalls.c:204`) but has no data path:
    - `inet_write` requires an established TCP connection (`socket_syscalls.c:156`).
    - `sys_sendto` ignores the destination address (`socket_syscalls.c:414-420`).
    - `recvfrom` zeroes the address length (`socket_syscalls.c:428`).
    - UDP demultiplexing is a fixed table of 8 callbacks for kernel users only (`net.c:264-279`).
  - So DNS (glibc `getaddrinfo`), multiplayer games, Steam networking, QUIC and mDNS cannot work.
- **Implementation requirements:**
  - A UDP protocol control block in a port hash table.
  - `bind` (port 0 picks an ephemeral port), `connect` filtering, and `sendto`/`sendmsg` with addresses.
  - `recvfrom`/`recvmsg` returning the source address, with `MSG_PEEK`, `MSG_DONTWAIT` and `MSG_TRUNC`.
  - A receive queue per socket, limited by `SO_RCVBUF` bytes. Overflow drops the datagram, as Linux does.
  - Checksum generation and verification, `SO_BROADCAST`, `SO_REUSEADDR`/`SO_REUSEPORT`, `IP_PKTINFO`, ICMP port-unreachable reported back as `ECONNREFUSED`, readiness through poll/epoll, and `recvmmsg`/`sendmmsg`.
- **Acceptance criteria:** glibc `getaddrinfo` resolves a name through the configured DNS server. A UDP echo round trip over loopback and over the NIC works.
- **Automated tests:** `OCARINA-ABI-UDP`:
  - A UDP echo pair on 127.0.0.1.
  - A small in-test DNS responder on 127.0.0.1:53 with a test `resolv.conf`, so `getaddrinfo("test.invalid")` works without internet.
  - `-netdev user` DNS at 10.0.2.3 resolving `10.0.2.2.in-addr.arpa`, which is optional.
- **Dependencies:** NET-1 (loopback, ICMP).

#### NET-3 ✅ Done 2026-12-13 (worktree-agent-a67fbc12505a44171) — Rewrite TCP correctly per RFC 9293  [Critical]  Complexity: XL
- **Why it matters:** the current TCP cannot carry data reliably.
  - **Sending is broken.**
    - Sequence numbers are compared with ring-buffer indices: `p->snd_nxt < p->tx_head` with `snd_nxt = ISS + 1` and `tx_head` starting at 0 (`kernel/net/tcp/tcp.c:166,224,404`). For almost every ISS nothing is ever sent.
    - Data is read at `snd_nxt % size` but written at `tx_head % size`.
    - `tx_tail` never moves on ACK, so `tx_avail` underflows after 64 KiB.
  - **Receiving corrupts the stream.**
    - Any segment is appended without checking `seq == rcv_nxt` or free space (`tcp.c:350-357`), so duplicates, reordering and overflow corrupt the stream.
    - The advertised window is a constant (`tcp.c:140`).
  - **The state machine and lifetimes are wrong.**
    - A SYN is never retransmitted (`tcp.c:225,418`).
    - An RST is accepted without sequence validation (`tcp.c:316`).
    - The checksum is never verified on receive.
    - `CLOSE_WAIT` sends FIN before the application closes, which breaks half-close (`tcp.c:431-435`).
    - The 9th pending connection overwrites the listen backlog (`tcp.c:338-342`).
    - An RST frees the PCB while the socket still points at it (`tcp.c:316`, `socket_syscalls.c:150`). The slot is then reused by another connection, so data can leak between connections.
  - **Security and memory.**
    - The ISS is predictable (`tcp.c:82`).
    - 32 static PCBs with 128 KiB buffers each make 4 MiB of always-resident BSS (`tcp.c:29-31,77`), which breaks rule 5.
- **Implementation requirements:**
  - PCBs allocated per connection from a slab, with refcounts shared with the socket, in a 4-tuple hash table (this covers the TCP part of S8).
  - Send and receive buffers that grow on demand up to `SO_SNDBUF`/`SO_RCVBUF`.
  - A sequence-space ring and an out-of-order reassembly queue.
  - The full RFC 9293 state machine, including simultaneous open and close.
  - ISS per RFC 6528 (keyed hash), RST and SYN validation per RFC 5961, RTO per RFC 6298 (measured SRTT/RTTVAR, Karn's algorithm), and SYN and SYN-ACK retransmission.
  - MSS option, persist timer for a zero window, keepalive, and a TIME_WAIT of 2×MSL.
  - Connection errors reported through `SO_ERROR`. A nonblocking `connect` completes through `POLLOUT`, and `poll` reports `POLLHUP`/`POLLERR`.
  - `shutdown(SHUT_WR)` sends FIN only then.
  - All timers on the kernel timer facility, with no per-tick scan of every PCB.
- **Acceptance criteria:**
  - A 64 MiB transfer guest→host and host→guest has a matching SHA-256.
  - Half-close works.
  - 500 connect/close cycles leave no leaked PCBs (Q1).
  - With a debug drop knob discarding 5% of segments, the transfer still completes intact.
- **Automated tests:** `smoke_test.sh` starts a host Python TCP sink/echo, reached through `-netdev user,guestfwd=` or at 10.0.2.2. The `OCARINA-ABI-TCP` area runs the transfers, loopback client and server, half-close and a nonblocking connect to a refused port (`ECONNREFUSED` through `SO_ERROR`).
- **Dependencies:** NET-1. Should land with S3 (timers) and S7 (receive interrupts), but can run on the tick.

#### NET-4 ✅ Done 2026-12-13 (worktree-agent-a67fbc12505a44171, worktree-agent-a2cc00b1a0a307328): client state machine, options, routes, resolv.conf, timesyncd drop-in, clock syscalls, scripted self-test (now with DHCPRELEASE), QMP `set_link` INIT-REBOOT check, Linux's NTP PLL/FLL discipline in adjtimex (step 6 checks a 500 ppm frequency offset and a decaying `STA_PLL` offset), DHCPRELEASE through `network_shutdown()`, called by `system_power_down` (PWR-2) for every power-off and restart — DHCP per RFC 2131, per-interface configuration, routing table, and DNS/NTP configuration  [Critical]  Complexity: M
- **Why it matters:**
  - The DHCP transaction id is fixed at `0xDEADBEEF` (`net.c:300`).
  - The REQUEST has no server identifier, option 54 (`net.c:338-345`).
  - The lease time is ignored and the lease is never renewed or rebound (`net.c:361-363`), so real networks drop the host after the lease expires.
  - When no router is offered, the gateway falls back to QEMU's 10.0.2.2 (`net.c:349`).
  - The DNS servers in option 6 are ignored: `/etc/resolv.conf` is hard-coded to `nameserver 10.0.2.3` and `/etc/hosts` to 10.0.2.15 (`kernel/core/main.c:259-266`).
  - There is one global IPv4 configuration (`kernel/net/core/net.h:34-38`), with no handling when the link goes down or comes back.
  - Nothing sets the clock: `clock_settime`, `settimeofday` and `adjtimex` (syscalls 227, 164, 159) are missing, so TLS certificate checks depend on the CMOS clock. On a Windows dual boot the CMOS clock holds local time.
- **Implementation requirements:**
  - A DHCP client state machine per interface: INIT, SELECTING, REQUESTING, BOUND, RENEWING, REBINDING, INIT-REBOOT. Random transaction id, randomised exponential backoff, T1/T2/lease timers, and DHCPRELEASE at shutdown.
  - Parse options 1, 3, 6, 15, 26, 42, 51, 54, 58, 59 and 121.
  - IPv4 configuration per interface and a longest-prefix-match routing table.
  - Rewrite `/etc/resolv.conf` atomically (temp file + rename) from the lease. Remove the hard-coded QEMU values.
  - Add `clock_settime`, `settimeofday`, `adjtimex`/`clock_adjtime` so an unmodified userspace NTP client (`systemd-timesyncd` or `chrony`) can run with the option-42 servers.
- **Acceptance criteria:**
  - `resolv.conf` matches what the DHCP server sent.
  - A lease expiring in the self-test drops the address, and renewal at T1 sends a unicast REQUEST.
  - Unplugging and replugging the link (QEMU `set_link`) triggers INIT-REBOOT.
- **Automated tests:**
  - Smoke step 6 with `-netdev user,dns=10.0.2.3,domainname=ocarina.test`. `linux_abi_test` checks that `/etc/resolv.conf` contains `nameserver 10.0.2.3` and `search ocarina.test`.
  - A kernel self-test feeds a scripted OFFER/ACK with a 4 s lease and expects `[DHCP] renewed` and `[DHCP] lease expired`.
  - `set_link` through the QEMU monitor.
- **Dependencies:** NET-2 (UDP), S3 (timers, preferred).

#### NET-5 ✅ Done 2026-12-13 (worktree-agent-a67fbc12505a44171, worktree-agent-a2cc00b1a0a307328): `SIOCGIF*`/`SIOCSIF*` ioctls, `/proc/net/route`, the `AF_NETLINK` socket core (`kernel/linux/netlink_socket.c`), `NETLINK_ROUTE` dumps, notifications and `RTM_NEW*`/`RTM_DEL*` requests for addresses, routes and links (step 6 and busybox `ip route`), `NETLINK_KOBJECT_UEVENT` sockets, `NETLINK_GENERIC` with nlctrl and the shim's nl80211 (`iw dev` in step 14), the shim's `dev_open`, one ifindex space with the shim and shim interface unregister; the uevent producer is COMPAT-2 — `AF_NETLINK` (route and uevent) and the `SIOCGIF*` ioctls  [Critical]  Complexity: L
- **Why it matters:**
  - Every family except `AF_UNIX` and `AF_INET` returns `EAFNOSUPPORT` (`socket_syscalls.c:212`).
  - AF_INET sockets have no ioctl (`socket_syscalls.c:167-170`), so `SIOCGIFCONF`, `SIOCGIFINDEX` and `SIOCGIFADDR` return `ENOTTY`.
  - Without netlink, glibc `getifaddrs`, `if_nameindex` and the `AI_ADDRCONFIG` handling in `getaddrinfo` fail. So do Wine's `iphlpapi` (`GetAdaptersAddresses`), Chrome's network-change notifier, NetworkManager and `ip`.
  - `NETLINK_KOBJECT_UEVENT` is how udev learns about hotplug (COMPAT-2).
- **Implementation requirements:**
  - A netlink socket core: `SOCK_RAW`/`SOCK_DGRAM`, multicast groups, `nlmsghdr` framing, `NLM_F_DUMP`, ACK and error messages, and the `NETLINK_ROUTE` messages `RTM_GETLINK`, `RTM_GETADDR`, `RTM_GETROUTE`, `RTM_NEWADDR`/`RTM_DELADDR` notifications, with attributes encoded as in the Linux UAPI.
  - `NETLINK_KOBJECT_UEVENT` broadcast.
  - `SIOCGIFCONF`, `SIOCGIFFLAGS`, `SIOCGIFINDEX`, `SIOCGIFNAME`, `SIOCGIFADDR`, `SIOCGIFNETMASK`, `SIOCGIFHWADDR` and `SIOCGIFMTU`.
- **Acceptance criteria:** `getifaddrs` lists `lo` and `eth0` with their addresses. busybox `ip addr` and `ip route` print the configuration.
- **Automated tests:** `OCARINA-NET-NETLINK` (step 6) covers `getifaddrs`, `if_nameindex` (`lo` = 1), and an `RTM_NEWADDR` notification received after DHCP.
- **Dependencies:** NET-1 (`lo`), NET-4 (per-interface configuration).

#### GFX-1 DRM state per open file, plus DRM master and seat rules  [Critical] ✅ Done 2026-12-13 (worktree-agent-a4b5adee3e75c780a): state per open file, release on close and exit, Linux master rules, GET_MAGIC/AUTH_MAGIC, lease ioctls EOPNOTSUPP; seat switching (logind) belongs to the session manager
- **Why it matters:**
  - DRM client state is kept per process, not per open file (`kernel/drm/drm.c:68-97`, `docs/drivers/graphics.md:72-76`). A process that opens `card0` and `renderD128` gets one GEM handle namespace. A `GEM_CLOSE` through one file then closes the other's handle, which Mesa and GBM do not expect.
  - `SET_MASTER` and `DROP_MASTER` always succeed (`drm.c:329-330`), so any process, including a game, can modeset over the compositor.
  - Process exit does not release the client (`graphics.md:110`).
- **Implementation requirements:**
  - Give vnode operations the open file, with private data per open, as Linux `struct file` does.
  - Create a DRM client on each `open` and free it on the last `close` and on exit.
  - Master rules: the first opener of the primary node becomes master. Only the master may call the KMS set ioctls (`-EACCES` otherwise). `DROP_MASTER` and `SET_MASTER` follow Linux, with root or the previous master allowed back in. Lease and auth stubs return correct errors.
- **Acceptance criteria:**
  - Two files opened by one process have separate handle namespaces.
  - A non-master `SETCRTC` returns `EACCES`.
  - Killing the master restores the firmware scanout.
- **Automated tests:** extend `userspace/drm_test` with checks for two files, a non-master modeset attempt and handle isolation.
- **Dependencies:** Q2 (vnode refcount).

#### GFX-2 Universal planes, KMS properties and atomic modesetting  [Critical]  Complexity: L
- **Why it matters:**
  - Connectors report no properties (`kernel/drm/drm_mode.c:201`).
  - `SET_CLIENT_CAP(ATOMIC)` returns `EOPNOTSUPP` and `UNIVERSAL_PLANES` returns `EINVAL` (`graphics.md:49`). The plane, property, ATOMIC, GETFB, CURSOR and WAIT_VBLANK ioctls are all missing (`graphics.md:67`).
  - Real compositors (wlroots, KWin, Mutter, gamescope) and the U1 compositor need planes and properties, and gamescope needs atomic.
- **Implementation requirements:**
  - Plane objects: one primary and one cursor per CRTC. The cursor goes through the virtio-gpu cursor queue (`UPDATE_CURSOR`/`MOVE_CURSOR`).
  - A generic property and blob registry: `MODE_ID`, `ACTIVE`, `CRTC_ID`, `FB_ID`, `SRC_*`/`CRTC_*`, `IN_FORMATS`, `type`, `EDID`, `DPMS`, `link-status`, `non-desktop`.
  - The ioctls `GETPLANERESOURCES`, `GETPLANE`, `SETPLANE`, `OBJ_GETPROPERTIES`, `OBJ_SETPROPERTY`, `GETPROPBLOB`, `CREATEPROPBLOB`/`DESTROYPROPBLOB`, `CURSOR`/`CURSOR2`, `GETFB2`.
  - `ATOMIC` with `TEST_ONLY`, `NONBLOCK`, `ALLOW_MODESET` and `PAGE_FLIP_EVENT`, using check-then-commit state objects.
- **Acceptance criteria:**
  - `modetest -p` lists the planes.
  - libdrm's `atomictest`-style commit (and `kmscube`, once Mesa runs) flips through atomic.
  - The cursor plane moves the hardware cursor.
- **Automated tests:** `drm_test` adds atomic test-only plus a real commit, a cursor update and a property dump compared with expected IDs.
- **Dependencies:** GFX-1.

#### GFX-3 🟡 Partly done 2026-12-13 (worktree-agent-ae7ea7304af18dc8b): control-queue commands complete from the MSI-X interrupt and sleep on a wait queue; remaining: fence contexts per ring, real `sync_file` and syncobj, vblank timer, per-job timeouts and reset, compositor wake-ups — Asynchronous fences, vblank pacing and GPU hang recovery  [Critical]  Complexity: L
- **Why it matters:**
  - A page flip completes and sends its event at once (`drm_mode.c:277-295`). Games and compositors therefore have no vsync pacing: they spin at unlimited frame rate and burn CPU and GPU.
  - Out-fences are always signalled because every submission is synchronous (`graphics.md:31-33,62`), so CPU and GPU never overlap.
  - Command completion busy-polls with `pause` (`hal/display/virtio_gpu.c:371-382`).
  - One timeout disables the GPU for good (`virtio_gpu.c:380`).
- **Implementation requirements:**
  - Complete virtqueue commands from the interrupt handler (with S7).
  - A fence context per virgl ring. Real `sync_file` fds signalled by fence interrupts, and the `SYNCOBJ_*` ioctls including timeline points (Mesa and Vulkan need them).
  - A software vblank timer per CRTC at the mode's refresh rate. Flips complete on the next vblank. Add `WAIT_VBLANK`, `CRTC_GET_SEQUENCE` and `CRTC_QUEUE_SEQUENCE`.
  - Per-job timeouts. On a hang: reset the virtio device, re-create the scanout and the GEM resources still alive, mark the guilty context lost (`-ENODEV` on its next submit, so GL robustness reports a lost context), and keep the firmware console usable.
  - Fold in the userspace compositor's 16 ms wake-ups (`userspace/compositor/compositor.c:408`): poll with no timeout and paint on flip events.
- **Acceptance criteria:**
  - Back-to-back flips are paced at 60 Hz ± 1 ms.
  - An idle compositor makes 0 wake-ups per second.
  - An injected never-signalling fence (debug knob) recovers within 2 s and the next client renders.
- **Automated tests:** `drm_test` measures 30 flip intervals, polls an out-fence (it must become readable after `WAIT`), and runs the hang-injection path on the virgl machine.
- **Dependencies:** S3 (timers), S7 (interrupts), GFX-2.

#### INP-1 A proper evdev core: one node per device, events per open file, ioctls, correct keycodes  [Critical]  Complexity: M  🟡 Partly done 2026-12-12 (worktree-agent-add5062d902e800a2): `hal/input/evdev.c` registry (hotplug nodes event2+, `CLOCK_MONOTONIC`, `SYN_DROPPED`, the read-only ioctls incl. `EVIOCGABS`) used by report-protocol HID; remaining: per-open clients, keyboard and mouse on it, keycodes, `EV_REP`/LEDs, `EVIOCSABS`/`GREP`/`GMTSLOTS`, mouse fixes
- **Why it matters:**
  - **Fixed, shared nodes.** Only static `event0` and `event1` exist (`kernel/vfs/devfs.c:326-329`). Each has one global ring that every reader drains (`devfs.c:185-189`), so two readers steal each other's events.
  - **Missing data.**
    - Timestamps are always 0 (`devfs.c:171-177`).
    - There is no ioctl operation (`devfs.c:249-250`), so `EVIOCGBIT`, `EVIOCGNAME`, `EVIOCGABS`, `EVIOCGRAB` and the others are missing.
    - A keyboard event is followed by no `EV_SYN` (`hal/input/kbd.c:66`).
  - **Wrong mouse data.** The mouse reports button presses only, never releases, and has no middle button or wheel (`hal/input/mouse.c:101-105`).
  - **Wrong keycodes.** Raw set-1 scancodes go out without the E0 prefix (`kbd.c:65-66`), so Right Ctrl reads as Left Ctrl and the arrow keys read as keypad keys. USB HID reports are converted into synthetic set-1 scancodes.
  - libinput, SDL, Wine's `winebus` and a Wayland compositor cannot work on top of this.
- **Implementation requirements:**
  - An `input_device` registry: name, IDs, capability bitmaps, absolute-axis info.
  - `/dev/input/eventN` created and removed on hotplug.
  - A client per open file with its own ring, and `SYN_DROPPED` on overflow.
  - `CLOCK_MONOTONIC` timestamps, with `EVIOCSCLOCKID`.
  - The ioctls `EVIOCGVERSION`, `GID`, `GNAME`, `GPHYS`, `GUNIQ`, `GPROP`, `GBIT`, `GKEY`, `GLED`, `GSW`, `GABS`/`SABS`, `GRAB`, `GREP`/`SREP`, `GMTSLOTS`.
  - `EV_MSC/MSC_SCAN`, `EV_REP` autorepeat, and `EV_LED` writes that drive the PS/2 and USB keyboard LEDs.
  - Tables mapping set-1 (with E0) and HID usages to `KEY_*` codes.
  - The IntelliMouse wheel, buttons 4 and 5, and release events.
  - Keyboard layouts stay in userspace (xkbcommon). `hal/input/kbd_layout.c` is for the kernel console only.
- **Acceptance criteria:**
  - `evtest` shows correct names, bits, timestamps and SYN framing.
  - Right Ctrl reports `KEY_RIGHTCTRL` (97).
  - Two readers both receive every event.
  - Plugging a USB keyboard creates a new event node.
- **Automated tests:** a smoke step sends keys and mouse movement through the QEMU monitor (`sendkey ctrl_r`, `mouse_button`, `mouse_move`). An `OCARINA-ABI-EVDEV` test program reads them through two files and checks codes, `EV_SYN` and the ioctl results.
- **Dependencies:** S7 (wake readers from the interrupt). This is a prerequisite for H2-2's gamepad output.

#### INP-2 Game controller stack beyond the HID parser (`hidraw`, `uinput`, Xbox `xpad`/GIP, force feedback)  [Critical]  Complexity: L
- **Why it matters:**
  - Only boot-protocol keyboards and mice exist (`docs/hardware.md`, Input row). H2-2 adds the report-descriptor parser but nothing else.
  - SDL's HIDAPI drivers and Steam Input talk to DualShock 4, DualSense, Switch Pro and Steam Controller pads through `/dev/hidraw*`.
  - Steam Input creates virtual Xbox pads through `/dev/uinput`.
  - Xbox 360, One and Series pads are vendor-class devices (XInput and GIP), not HID.
  - Rumble needs `EV_FF`.
  - None of these exist.
- **Implementation requirements:**
  - `/dev/hidrawN`: read, write, the `HIDIOCGRDESC`/`GRAWINFO`/`G`/`SFEATURE` ioctls and poll.
  - `/dev/uinput`: the `UI_DEV_SETUP`, `UI_SET_*BIT`, `UI_DEV_CREATE` and `UI_ABS_SETUP` ioctls, with force-feedback upload callbacks.
  - An `xpad` USB class driver: Xbox 360 wired protocol and the GIP handshake for One/Series, mapped to the Linux gamepad layout (`BTN_SOUTH`, `ABS_X`…).
  - `EV_FF`: `EVIOCSFF`, `EVIOCRMFF` and playback through writes. Rumble for HID pads through output reports, and for xpad.
  - The Linux `hid-sony`/`hid-playstation` style mappings for the common pads.
- **Acceptance criteria:**
  - SDL `testcontroller` sees a QEMU-passthrough or real Xbox pad, and rumble plays.
  - A test can create a uinput gamepad and read it back through evdev.
- **Automated tests:** `OCARINA-ABI-UINPUT` creates a virtual pad, injects `BTN_SOUTH` and `ABS_X` and reads them back. QEMU `usb-host` passthrough is a manual real-hardware check (HW round).
- **Dependencies:** H2-2, INP-1, COMPAT-2 (udev rules and the `uaccess` tag need sysfs).

#### COMPAT-1 A real `/proc`  [Critical]  Complexity: L
- **Why it matters:**
  - procfs is two static strings. `/proc/self/status` reports `Pid: 1` for every process (`kernel/vfs/procfs.c:30-35,53-62`).
  - There is no `/proc/<pid>`, `maps`, `cmdline`, `stat`, `fd/` listing, `mountinfo`, `cpuinfo`, `meminfo`, `stat`, `uptime` or `sys/` tree.
  - Programs that read these:
    - glibc `pthread_getattr_np` reads `/proc/self/maps` (used by Rust, Java and V8).
    - Steam tracks game processes through `/proc/<pid>/stat` and `cmdline`.
    - Proton and games check `/proc/sys/vm/max_map_count`.
    - `closefrom` and posix-spawn implementations list `/proc/self/fd`.
    - Wine reads `/proc/cpuinfo`.
    - `ps`, `top` and a Task Manager (U6) need it.
- **Implementation requirements:**
  - A synthetic procfs whose `lookup`/`readdir` generate entries from the process table.
  - `/proc/self` and `/proc/thread-self` as symlinks.
  - Per process: `stat`, `status` (real values), `cmdline`, `environ`, `comm` (writable), `maps`, `smaps_rollup`, `exe`/`cwd`/`root`, `fd/` and `fdinfo/`, `task/<tid>/`, `mountinfo`, `mounts`, `limits`, `oom_score_adj`, `auxv`.
  - Global: `cpuinfo` from CPUID, `meminfo` from the PMM counters (Q1), `stat`, `uptime`, `loadavg`, `filesystems`, `mounts`.
  - `sys/kernel/{osrelease,pid_max,random/boot_id,random/uuid}`, `sys/vm/max_map_count`, `sys/fs/file-max` and `sys/fs/inotify/*`.
  - Content generated at read time, with no static buffers.
- **Acceptance criteria:**
  - busybox `ps`, `top -n1`, `free` and `mount` show correct data.
  - `pthread_getattr_np` on the main thread succeeds.
  - Listing `/proc/self/fd` matches the open descriptors.
- **Automated tests:** `OCARINA-ABI-PROC` compares `/proc/self/stat` with `getpid`/`getppid`, parses `maps` for the stack, lists `fd/`, and reads `cpuinfo`/`meminfo` fields.
- **Dependencies:** Q1 (memory counters).

#### COMPAT-2 🟡 Partly done 2026-12-14 (worktree-agent-ae7ea7304af18dc8b, worktree-agent-a888b931eb43e51e6): `st_rdev`, sysfs on the PWR-3 driver model (every PCI/virtio/USB/ACPI device, `/sys/class/{drm,net,block,sound,mem,input}`, PCI attributes, `/sys/devices/system/cpu` with topology, `/sys/block`, `/sys/dev/{char,block}`), Linux numbers for mem, input (evdev devices), sound, DRM and block, a `uevent` file per device and the `NETLINK_KOBJECT_UEVENT` producer, the udevd decision in architecture.md, `OCARINA-ABI-SYSFS` and the step 11 USB hot-unplug uevent; remaining: tty 4/5, misc 10 and hidraw (no such nodes exist yet: they come with their drivers), 13:64/65 for the PS/2 `event0`/`event1` (INP-1 moves them onto the evdev core), the `udevadm info` acceptance check once udevd runs — Device numbers, `/sys` and uevents (device discovery)  [Critical]  Complexity: L
- **Why it matters:**
  - `stat` never fills `st_rdev` (`kernel/linux/file_syscalls.c:278-290`) and `vnode_t` has no device number (`kernel/vfs/vfs.h:85-97`). libdrm's `drmGetNodeTypeFromFd` checks major 226 and fails, and so does Mesa's device lookup.
  - There is no `/sys` at all. Without it these cannot find devices:
    - libdrm's `drmGetDevices2` (venus and RADV device selection, the Vulkan loader)
    - libinput and udev
    - alsa-lib and PipeWire's card discovery
    - SDL and Steam hardware detection
    - `/sys/class/net` for the shell (`docs/architecture.md:63`)
- **Implementation requirements:**
  - Major and minor numbers in vnodes, matching Linux: mem 1, tty 4/5, misc 10, input 13, sound 116, DRM 226, hidraw and block dynamic.
  - A small kobject tree exported as sysfs:
    - `/sys/dev/char/M:m` symlinks
    - `/sys/class/{drm,input,sound,net,hidraw,block,tty}`
    - `/sys/bus/pci/devices/*/{vendor,device,class,subsystem_vendor,subsystem_device,revision,config,resource,uevent}`, plus the `driver` and `subsystem` links
    - `/sys/devices/system/cpu/{online,possible,present,cpuN/topology}`
    - `/sys/block`
  - A `uevent` file per device.
  - Broadcast `ADD`/`REMOVE`/`CHANGE` uevents over `NETLINK_KOBJECT_UEVENT` (NET-5).
  - Decide, and record in the architecture doc, to run an unmodified `systemd-udevd` or `eudev` rather than imitating `/run/udev`.
- **Acceptance criteria:**
  - `drmGetDevices2` returns the virtio-gpu PCI device with both nodes.
  - `udevadm info /dev/input/event0` works once udevd runs.
  - `stat /dev/dri/card0` reports 226:0.
- **Automated tests:** `OCARINA-ABI-SYSFS` checks `st_rdev` of the DRM, input and null devices, resolves `/sys/dev/char/226:0/device/vendor` to `0x1af4`, and receives a uevent on USB hot-plug (QEMU `device_add` through the monitor).
- **Dependencies:** NET-5 (uevent socket), INP-1 (input devices).

#### COMPAT-3 Missing syscalls that Steam, Wine, SDL and Chrome call  [Critical]  Complexity: L  🟡 Partly done 2026-12-12 (worktree-agent-a922d30bc5fdf70e5): sched_setaffinity, getcpu, getpriority, setpriority added; remaining: the rest of the list
- **Why it matters:** these are not in the syscall table (checked against every `SYSCALL(table, …)` registration):
  - SysV IPC: `shmget`, `shmat`, `shmctl` (29-31) and `semget`…`msgctl` (64-71). X11 MIT-SHM needs them (Xwayland clients, Wine's X11 driver, the Steam client).
  - Timers: `getitimer`, `alarm`, `setitimer` (36-38) and `timer_create`…`timer_delete` (222-226).
  - Scheduling: `sched_setaffinity` (203), `sched_{set,get}{scheduler,param}`, `sched_get_priority_max/min` (142-148), `getpriority`/`setpriority` (140/141). Wine, PipeWire and games set priorities and affinity.
  - Files: `link`/`linkat` (86/265), `utime`/`utimes`/`futimesat` (132/235/261), `fallocate` (285), `sendfile` (40), `copy_file_range` (326).
  - Other: `times` (100), `personality` (135), `process_vm_readv`/`writev` (310/311; Wine `NtReadVirtualMemory`), `membarrier` (324; .NET and Unity IL2CPP), `getcpu` (309), `pidfd_open` and `pidfd_send_signal` (434/424), `recvmmsg`/`sendmmsg` (299/307).
  - No pseudo-terminals: no `/dev/ptmx` and no devpts. Terminal emulators and `ssh` need them.
- **Implementation requirements:**
  - Implement each call with Linux semantics and the UAPI structs, using existing subsystems:
    - SysV shm on top of the shared anonymous files that `/dev/shm` already uses, with IPC IDs and `IPC_RMID` deferred until the last detach.
    - Interval and POSIX timers as signal sources on the kernel timer heap.
    - Affinity masks stored per thread now and honoured by S1.
  - Add devpts with `TIOCGPTN`, `TIOCSPTLCK`, a line discipline (canonical and raw mode, echo, `ISIG`), and job-control signals.
  - Remove the matching rows from the "Known gaps" section of `docs/linux-abi.md`.
- **Acceptance criteria:** each call matches Linux results and errno in the test program. `xdpyinfo` lists the MIT-SHM extension (later, with Xwayland). busybox `script` runs through a pty.
- **Automated tests:** new areas `OCARINA-ABI-SYSV` (shm shared across fork, semaphore operation), `-TIMERS` (`setitimer` delivers `SIGALRM`, `timer_create` with `SIGEV_THREAD_ID`), `-SCHED`, `-LINK` (hard link count) and `-PTY` (`openpty`, write to master, read from slave in raw mode).
- **Dependencies:** S3 (precise timers, preferred).

#### COMPAT-4 Gaming synchronisation: `futex_waitv`, `/dev/ntsync`, priority-inheritance futexes, growable fd table  [Critical]  Complexity: M  ✅ Done 2026-12-13 (worktree-agent-a8961074dc03885cc): tests `OCARINA-ABI-FD-LIMIT`, `-FUTEX-WAITV`, `-PI-FUTEX`, `-NTSYNC`, plus a leak-test scenario; priority boosting waits for S2
- **Why it matters:**
  - `futex_waitv` (449) is missing and there are no priority-inheritance futexes (`docs/linux-abi.md`, futex row). Proton's fsync needs `futex_waitv`, and PipeWire and glibc `PTHREAD_PRIO_INHERIT` mutexes need priority inheritance.
  - The fd table is a fixed `FD_MAX = 256` (`kernel/linux/fd.h:6`) and `RLIMIT_NOFILE` is pinned to it (`kernel/linux/system_syscalls.c:75`). Proton's esync needs a limit of at least 524288.
  - So the only sync mode left for Wine is the slow server round trip.
  - Wine 10 and later and recent Proton prefer `/dev/ntsync` (Linux 6.14), which matches NT semantics exactly.
- **Implementation requirements:**
  - `futex_waitv`: up to 128 waiters on one wait entry, with 32-bit futexes and the private flag.
  - `FUTEX_LOCK_PI`, `UNLOCK_PI`, `TRYLOCK_PI` and `CMP_REQUEUE_PI`, with priority boosting when S2 lands. Until then, owner handoff without the boost.
  - An fd table that grows on demand: an array that doubles plus a bitmap, with `RLIMIT_NOFILE` raisable up to `nr_open = 1048576`. This keeps idle RAM small.
  - A `/dev/ntsync` misc device following the Linux UAPI: `NTSYNC_IOC_CREATE_SEM`, `CREATE_MUTEX`, `CREATE_EVENT`, `WAIT_ANY`, `WAIT_ALL`, plus the semaphore, mutex and event operations.
- **Acceptance criteria:**
  - `futex_waitv` wakes on any of N futexes.
  - A process can open 100,000 eventfds after `setrlimit`.
  - The ntsync UAPI selftest cases from Linux `tools/testing/selftests/drivers/ntsync` pass.
- **Automated tests:** an `OCARINA-ABI-GAMESYNC` area that runs a port of the ntsync selftests, 64 threads × `futex_waitv`, a priority-inheritance mutex handed between threads, and an fd-limit stress test with a leak check (Q1).
- **Dependencies:** Q1, Q2.

### Can wait

#### FS-5 Replay the ext4 journal in memory for read-only mounts  [Can wait]  Complexity: M
- **Why it matters:** an ext4 disk that Linux did not shut down cleanly mounts "without replay" (`ext2.c:357-359`). Metadata in the journal is ignored, so reads can return stale directories and inodes, or garbage. Metadata checksums are never verified (`docs/filesystems.md`).
- **Implementation requirements:**
  - Parse the jbd2 journal: superblock v1/v2, descriptor, commit and revoke blocks, the 64-bit and `CSUM_V2`/`V3` variants.
  - Run the three passes (scan, revoke, replay) into an in-memory remap table (block → journal block), consulted by `read_block`, without writing the disk.
  - Verify the `metadata_csum` crc32c of the superblock, group descriptors, inodes and extent blocks, and fail with `EIO`.
  - H5-2's journaled write path reuses this code.
- **Acceptance criteria:** an image with a committed but unreplayed transaction (created on the host with `debugfs` or by killing a `-o journal_checkpoint` loop) shows the post-transaction contents.
- **Automated tests:** `make_linux_disks.sh` builds a "needs recovery" image. `linux_abi_test` checks that the file created in the journaled transaction exists.
- **Dependencies:** FS-1.

#### NET-6 TCP throughput: window scaling, SACK, timestamps, congestion control  [Can wait]  Complexity: L ✅ Done 2026-12-14 (worktree-agent-ae06b0ae40cb37e14): RFC 7323 window scaling (shift 7 for 6 MiB) and timestamps with PAWS, RFC 2018 SACK with out-of-order data kept in the receive ring, RFC 6675 recovery with all NextSeg rules, NewReno for non-SACK peers, CUBIC (RFC 9438) by default, RFC 7661 cwnd validation, receive and send buffer auto-tuning as Linux, `TCP_INFO`. Loopback under QEMU without KVM: about 30 MiB/s, and 1% loss costs less than 2× (test floor 10 MiB/s, limit 3×). The 500 Mbit/s guest-to-host goal needs KVM; under TCG the 64 MiB slirp echo prints its rate ([network-stack.md](network-stack.md#tcp))
- **Why it matters:** with no window scaling, the window caps at 64 KiB, which limits a connection to about 6 Mbit/s at 80 ms round-trip time. That makes downloading Steam games impractical. There is no congestion control at all (no `cwnd`), so the stack is unfair to other traffic and collapses under loss.
- **Implementation requirements:**
  - RFC 7323 window scaling and timestamps, RFC 2018 SACK with RFC 6675 loss recovery, and RFC 5681 slow start and congestion avoidance with NewReno (RFC 6582) first, then CUBIC (RFC 9438) as the default.
  - Delayed ACK (RFC 1122) and Nagle, with `TCP_NODELAY`.
  - Receive buffers that auto-tune up to `tcp_rmem` max.
  - `TCP_INFO`.
- **Acceptance criteria:** at least 500 Mbit/s guest-to-host on virtio-net under `-netdev user`, or the slirp limit. With 1% drop (debug knob) the throughput stays within 3× of loss-free.
- **Automated tests:** a timed 256 MiB transfer in the NET-3 harness that prints throughput. The test fails below a floor, and checks `getsockopt(TCP_INFO)` fields.
- **Dependencies:** NET-3.

#### NET-7 IPv6  [Can wait]  Complexity: L  ✅ Done 2026-12-14 (worktree-agent-ae06b0ae40cb37e14): IPv6 input/output, ICMPv6, NDP, MLDv2 minimum, SLAAC with RFC 7217 stable and RFC 8981 temporary addresses, DAD, RFC 6724 source selection, dual-stack `AF_INET6` with `IPV6_V6ONLY`, DHCPv6 (stateful and stateless), RDNSS and DHCPv6 name servers in `resolv.conf`, rtnetlink IPv6 addresses and routes, `/proc/net/if_inet6`, `/proc/net/ipv6_route`, `OCARINA-NET-IPV6` (see network-stack.md)
- **Why it matters:** there is no IPv6 anywhere, and `AF_INET6` returns `EAFNOSUPPORT` (`socket_syscalls.c:212`). Many networks are IPv6-first, and Chrome and Steam use it when it is available.
- **Implementation requirements:**
  - IPv6 input and output with extension-header walking, ICMPv6, NDP (RFC 4861) on the NET-1 neighbour cache, and SLAAC (RFC 4862) with RFC 7217 stable privacy addresses.
  - The DAD/MLD minimum.
  - Dual-stack `AF_INET6` sockets with `IPV6_V6ONLY`.
  - `::1` on `lo`.
  - Optional DHCPv6 and the RDNSS option (RFC 8106) written to `resolv.conf`.
- **Acceptance criteria:** `ping6 ::1` and a TCP/UDP echo over `::1` work. A SLAAC address is configured under QEMU `-netdev user,ipv6=on`.
- **Automated tests:** an `OCARINA-ABI-IPV6` area that runs the loopback echo and checks `getifaddrs` for a global address from slirp's `fec0::/64` prefix.
- **Dependencies:** NET-1, NET-2, NET-3, NET-5.

#### NET-8 Packet filter and per-application network isolation  [Can wait]  Complexity: M ✅ Done 2026-12-14 (worktree-agent-ae06b0ae40cb37e14): chains at ingress, local in, forward and local out, compiled to a port index; conntrack with a keyed 5-tuple hash, TCP progress and Linux timeouts; the default denies inbound and allows established, loopback, ND/MLD and DHCP answers; the `ocarina_fw` generic netlink rule API (nftables compatibility weighed and documented); the `PR_OCARINA_SET_NO_NETWORK` process tag gives `EACCES`; `OCARINA-ABI-FIREWALL` ([network-stack.md](network-stack.md#packet-filter))
- **Why it matters:** there is no packet filter at all. The network permission prompts in U7 and the server edition both need one.
- **Implementation requirements:**
  - Hook points: ingress, local in, local out and forward.
  - Rule sets compiled to a match tree (or nftables-compatible netlink later), with connection tracking (5-tuple hash, TCP state, timeouts).
  - Socket ownership by cgroup or process for per-application policy.
  - Default policy: deny inbound, allow established.
- **Acceptance criteria:** inbound connections to an unlisted port get RST or are dropped. A process tagged "no network" gets `EACCES`/`EPERM` on `connect`.
- **Automated tests:** a loopback listener plus a rule test in `OCARINA-ABI-FIREWALL`.
- **Dependencies:** NET-3, NET-5, FS-2 (credentials).

#### GFX-4 Multiple monitors, hotplug, and EDID-derived modes  [Can wait]  Complexity: M
- **Why it matters:**
  - Only virtio-gpu scanout 0 is read (`hal/display/virtio_gpu.c:470`). There is one CRTC and one connector (`drm_mode.c:6-8,178-183`).
  - The mode list is one or two synthesized timings (`drm_mode.c:142-146`). EDID is used only for the physical size.
  - There is no hotplug: no `VIRTIO_GPU_EVENT_DISPLAY` handling and no uevent.
  - U6 needs duplicate and extend modes, and DPI and scale need the real physical sizes.
- **Implementation requirements:**
  - One CRTC, encoder, connector and primary plane per enabled scanout, up to `num_scanouts`.
  - Re-read display info and EDID on the configuration-change interrupt, update the connector state, and send a `CHANGE` uevent with `HOTPLUG=1` on the card.
  - An EDID parser: base block DTDs, standard and established timings, the CTA-861 extension, preferred mode, physical size, and monitor name and serial for the `EDID` blob.
  - The `link-status` property.
- **Acceptance criteria:** with `-device virtio-gpu,max_outputs=2` both connectors list EDID modes. QEMU's monitor `set_link`/resize produces a hotplug uevent and an updated mode list.
- **Automated tests:** `drm_test` on a two-output machine checks that the connector count is 2, that the modes include the EDID preferred mode, and that a uevent arrives after a monitor-triggered resize.
- **Compositor side (owner, 2026-12-12):** the user arranges monitors by dragging tiles in Settings → Display; the compositor maps every output into one global coordinate space from that layout, moves the pointer across shared edges only (with "ease cursor movement" scaling for different heights and DPI), and restores the saved layout per monitor set on hotplug. See the "Display arrangement" row in `docs/ui-design.md`.
- **Dependencies:** GFX-2, COMPAT-2.

#### GFX-5 Several GPUs in one machine: hybrid laptops, two graphics cards, render offload  [Critical for gaming laptops]  Complexity: L
- **Why it matters (owner, 2026-12-12):**
  - Most gaming laptops have an integrated GPU (Intel/AMD) driving the panel and a discrete GPU (NVIDIA/AMD) for games. Many desktops have an iGPU plus a graphics card, and some have two cards.
  - Today the DRM layer knows one device (`/dev/dri/card0`, `renderD128`), the framebuffer comes from whichever GPU firmware chose, and nothing can render on one GPU and show the result on another.
- **Implementation requirements:**
  - One DRM device per GPU: `cardN` and `renderD128+N`, each with its own driver instance through the driver model (PWR-3) and its own `/sys/class/drm` entry with `boot_vga`, vendor and device IDs (so Mesa, Vulkan loaders and Steam enumerate both).
  - Boot GPU choice: the firmware's boot VGA device drives the console and the compositor by default; a setting can pick another.
  - Cross-GPU buffers: PRIME export/import between drivers with dma-buf fences (GFX-3), so a game rendered on the dGPU is shown by the iGPU ("PRIME render offload") and a monitor wired to the dGPU can show the iGPU desktop ("reverse PRIME").
  - Per-app GPU preference like Windows' *Graphics settings*: Automatic / Power saving (iGPU) / High performance (dGPU). The launcher sets `DRI_PRIME`, `__NV_PRIME_RENDER_OFFLOAD`, `MESA_VK_DEVICE_SELECT` / `DXVK_FILTER_DEVICE_NAME` for Wine games. Games default to High performance on AC power.
  - Power: an idle dGPU goes to runtime D3cold (ACPI `_PR3`, PWR-1/PWR-3) and wakes on first use, as Linux does; battery life must not drop because a dGPU stays awake.
  - Task Manager shows per-GPU load and which GPU each app uses (see `docs/design/task-manager-performance-mockup.png`).
- **Acceptance criteria:** in QEMU with two virtio-gpu devices both cards and render nodes exist and `vulkaninfo --summary` lists two devices; a test client renders on card1 and is scanned out by card0. On a real hybrid laptop a game launched as High performance renders on the dGPU while the panel stays on the iGPU, and the dGPU suspends when idle.
- **Automated tests:** QEMU boot with `-device virtio-gpu-pci -device virtio-gpu-pci`: `drm_test` checks two cards, two render nodes, PRIME export on one and import on the other, and a frame shown through the other card.
- **Dependencies:** GFX-1, GFX-3, PWR-3, COMPAT-2; real drivers after H7-2 (amdgpu, i915/xe, NVIDIA open), D3cold after PWR-1.

#### INP-3 Touchpads: PS/2 Synaptics/ALPS/Elantech and I2C-HID multitouch  [Can wait]  Complexity: XL
- **Why it matters:** the PS/2 driver speaks only the 3-byte relative protocol (`hal/input/mouse.c`). There is no multitouch evdev (`ABS_MT_*`, `INPUT_PROP_BUTTONPAD`) and no I2C-HID. Almost every laptop touchpad is I2C-HID or PS/2 Synaptics or Elantech.
- **Implementation requirements:**
  - PS/2 protocol detection and absolute modes (Synaptics, ALPS v3-v8, Elantech v2-v4) emitting multitouch protocol B.
  - An I2C core plus the Intel LPSS DesignWare I2C driver, ACPI `PNP0C50` enumeration, a GPIO interrupt (`INT33xx` pinctrl), and HID-over-I2C on top of the H2-2 parser (Windows Precision Touchpad usages).
- **Acceptance criteria:** libinput's `list-devices` shows a touchpad with tap and two-finger scroll on real hardware.
- **Automated tests:** a kernel self-test decoding recorded Synaptics and Elantech packet streams into expected multitouch events. Real hardware goes in the HW round.
- **Dependencies:** INP-1, H2-2, and an ACPI AML interpreter (not in the backlog; see the risks).

#### COMPAT-5 Namespaces, `mount`, `seccomp` and `ptrace` for containers and sandboxes  [Can wait]  Complexity: XL
- **Why it matters:**
  - Proton through Steam runs inside the Steam Linux Runtime. Its pressure-vessel launcher uses bubblewrap, which needs user and mount namespaces (and PID namespaces), `mount` with bind mounts and tmpfs, `pivot_root` and `uid_map`.
  - The real Chrome sandbox needs `seccomp-bpf` and `PR_SET_NO_NEW_PRIVS` (`docs/architecture.md:76`).
  - Crash reporters (breakpad in Steam and Chrome), gdb and strace need `ptrace`.
  - None of the syscalls exist: 101, 155, 165, 166, 272, 308 and 317 are all missing.
  - The mount table is a fixed global array of 32 entries (raised from 16 when step 12 reached 17 volumes) (`kernel/vfs/vfs.c:10`, `vfs.h:8`).
- **Implementation requirements:**
  - Mount namespaces: a per-process mount table shared by reference, bind and recursive-bind mounts, propagation flags in their basic form, `umount2` with `MNT_DETACH`, and tmpfs.
  - `pivot_root`, `chroot`.
  - User namespaces with `uid_map`/`gid_map` (needs FS-2), and PID namespaces.
  - `unshare`, `setns`, and `clone` with the `CLONE_NEW*` flags.
  - The classic-BPF `seccomp` interpreter with `SECCOMP_RET_*` (including TRAP to `SIGSYS`) and `PR_SET_NO_NEW_PRIVS`.
  - `ptrace`: attach, peek and poke, getregs and setregs, single step, syscall stops, and `PTRACE_O_*` events.
- **Acceptance criteria:** unmodified `bwrap --unshare-user --ro-bind / / --proc /proc true` exits 0, and a seccomp filter denies a chosen syscall with `SIGSYS`.
- **Automated tests:** `OCARINA-ABI-NAMESPACES`, `-SECCOMP` and `-PTRACE` (fork, trace the child's syscalls, compare the sequence), plus a static `bwrap` on the ext4 test disk.
- **Dependencies:** FS-2, COMPAT-1. H5-3 should go first because of the process-group and init work.

#### COMPAT-6 AF_UNIX completeness and real socket options  [Can wait, but D-Bus and Chrome need it early]  Complexity: M
- **Why it matters:**
  - AF_UNIX supports `SOCK_STREAM` only, in both `socket` and `socketpair` (`socket_syscalls.c:196,219`). Chrome IPC uses `SOCK_SEQPACKET`, and journald, udev control and many daemons use `SOCK_DGRAM`.
  - `setsockopt` is a no-op (`socket_syscalls.c:580-583`), so `SO_RCVTIMEO`, `SO_SNDTIMEO`, `SO_KEEPALIVE`, `SO_LINGER` and `TCP_NODELAY` are silently ignored.
  - `getsockopt` returns 0 for everything except `SO_TYPE` (`socket_syscalls.c:585-599`). So `SO_ERROR` hides a failed nonblocking `connect`, and `SO_PEERCRED` returns garbage. D-Bus EXTERNAL authentication needs `SO_PEERCRED` or `SCM_CREDENTIALS`.
  - The AF_UNIX buffer is a fixed 16 KiB (`docs/linux-abi.md`).
- **Implementation requirements:**
  - Datagram and seqpacket AF_UNIX that preserve message boundaries, including unconnected `sendto` to a bound path.
  - `SO_PEERCRED`, `SO_PASSCRED` with `SCM_CREDENTIALS`, and `SO_PEERSEC` returning `ENOPROTOOPT`.
  - Per-socket option storage with the semantics applied (timeouts feed `file_wait_ready`, buffer sizes), `SO_ERROR`, `SO_ACCEPTCONN`, `SO_DOMAIN` and `SO_PROTOCOL`.
  - `SIOCINQ`/`SIOCOUTQ`.
  - Buffers sized by `SO_SNDBUF`.
- **Acceptance criteria:** `dbus-daemon --session` accepts a `dbus-send` client. `SOCK_SEQPACKET` keeps record boundaries. `SO_RCVTIMEO` makes `read` time out with `EAGAIN`.
- **Automated tests:** an `OCARINA-ABI-UNIX` area for datagram and seqpacket boundaries, peer credentials across fork, the receive timeout, and `SO_ERROR` after a refused connect (with NET-3).
- **Dependencies:** FS-2 (real credentials in `SO_PEERCRED`).

### Extensions to existing tickets
- **S6 (page cache):** 🟡 Partly done 2026-12-12 (worktree-agent-aba9300f201a9e8be): private mappings of ext4/FAT files share page-cache pages, LRU reclaim; 2026-12-13 (worktree-agent-a298c513c46ee65de): shared ext4/FAT/exFAT mappings use the page cache, coherent with `read`/`write`, written back on `msync`, `fsync`, `sync` and vnode eviction (dirty bits collected at `munmap`); remaining: metadata buffer cache, CLOCK-Pro or two-list LRU, readahead, writeback thread.
  - Today a writable `MAP_SHARED` mapping of an ext4 or FAT file silently becomes a private copy, because those filesystems have no `page` operation (`memory_syscalls.c:57-62`, `fat.c:636-639`, `ext2.c:310-312`). Writes are lost and processes do not see each other's changes, which corrupts SQLite's WAL `-shm` file.
  - S6 must back shared file mappings with the page cache, write them back on `msync`, `munmap` and `fsync`, and add a buffer cache for filesystem metadata.
  - Without a cache, FAT re-reads a disk sector for every FAT entry (`fat.c:118-123,157-168`), and ext2 reads each directory block twice per lookup (`ext2.c:252`).
  - Add CLOCK-Pro or two-list LRU reclaim, readahead, and a writeback thread driven by deadlines that sleeps when nothing is dirty.
- **Q5 (concurrency audit):** add the unlocked shared buffers in the filesystems and the block layer: `ext2_filesystem_t.block_buffer`, `fat_filesystem_t.sector_buffer` and the single `block_bounce_buffer` (`kernel/block/block.c:18`). They need per-mount and per-device sleeping locks before S1. (The bounce buffer now has one sleeping lock, (worktree-agent-add5062d902e800a2); per-device locks remain.)
- **H5-3 (cryptographic `getrandom`):** also add `/dev/random` and `/dev/urandom` (neither exists, `devfs.c:319-336`), seeded from RDSEED/RDRAND plus interrupt jitter into a ChaCha20 generator, with Linux `GRND_NONBLOCK`/`GRND_INSECURE` semantics. TLS, the TCP ISS (NET-3) and the DHCP transaction id (NET-4) depend on it.
- **H8 (ALSA):** 🟡 Partly done 2026-12-12 (worktree-agent-add5062d902e800a2): all items except `/proc/asound/cards` (COMPAT-1); `/sys/class/sound` done 2026-12-14 (COMPAT-2).
  - Include the full PCM ioctl set (`HW_PARAMS`/`SW_PARAMS`, `SYNC_PTR`, mmap of the status and control pages, `TTSTAMP`) and `/dev/snd/controlC0` with `ELEM_LIST`/`INFO`/`READ`/`WRITE` and TLV.
  - Add `/dev/snd/timer`, period interrupts (no polling), `/proc/asound/cards` and `/sys/class/sound`. alsa-lib and PipeWire's udev-based card discovery need them, so this depends on COMPAT-1 and COMPAT-2.
- **H2-2 (HID parser):** ✅ Done 2026-12-12 (worktree-agent-add5062d902e800a2): each parsed device has its own evdev node with EV_ABS absinfo. Send the parsed devices to INP-1 evdev nodes with the proper `EV_ABS` ranges, not to the PS/2 path.

### Architectural risks found
1. **There is no persistent writable root filesystem.** `/` is ramfs, ext4 is read-only, and FAT cannot hold POSIX semantics (no symlinks, modes or hard links). Wine prefixes, Steam libraries, configs and the package manager are all blocked on H5-2's ext4 write path plus FS-2, FS-3 and FS-4. Plan how the root filesystem gets mounted and installed now.
2. ✅ Done 2026-12-13 (worktree-agent-a298c513c46ee65de): refcounted vnodes, dentry cache and open file descriptions; FAT inode numbers from the directory entry position; the mount table stays global (mount namespaces are SEC-12). **The VFS lacks a separate open-file layer, inode identity and reference counts.** Vnode operations never see the open file. FAT reports `st_ino` as a heap pointer while `readdir`'s `d_ino` is the entry offset (`fat.c:350,385`). The mount table is fixed and global. This blocks DRM state per open file, locks, unlink-while-open, inotify and namespaces. Do one VFS core refactor (file / inode / dentry, as Linux does) before more drivers grow on the current shape.
3. **Linux device discovery has no foundation.** There are no device numbers, no `/sys` and no uevents, so libdrm, Mesa and venus, libinput, PipeWire, SDL and Steam Input cannot find devices. Decide now to run unmodified udevd so `/run/udev` is not imitated piecemeal.
4. **The network stack is a prototype, not a base.** It has one global IPv4 configuration, static tables, tick polling, remotely triggerable out-of-bounds reads, and a TCP that never carried data in `make test`. Rewrite it (NET-1 to NET-4) instead of patching it, and add a real host-side TCP and UDP transfer test to the smoke suite before the U-phases rely on networking.
5. **There is no ACPI AML interpreter** (`docs/hardware.md`, ACPI row). I2C-HID touchpads, PCI interrupt routing through `_PRT`, battery, lid, backlight and laptop hotkeys all depend on it. Porting uACPI (MIT licence, compatible with GPL-2.0) is an unlisted prerequisite for laptops.
6. **Pointer-sized state is shared between subsystems without ownership.** A TCP PCB is freed under a live socket, a FAT node is freed under an open descriptor, and DRM objects are pinned. Q1 and Q2 must land before the large features above, or every new ticket will inherit lifetime bugs.
