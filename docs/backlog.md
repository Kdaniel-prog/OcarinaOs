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
| Q4 | **Fix the last 7 warnings** (compositor `g_font5x7`, setup `k_page_icons`, misleading indentation in `setup_wizard_datetime.c`, `.note.GNU-stack` on the assembly objects); lower `WARNING_LIMIT` to 0 | — |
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
