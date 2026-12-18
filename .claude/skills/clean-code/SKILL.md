---
name: clean-code
description: OcarinaOs code rules — full names (no abbreviations), no dead code, one-line comments, small functions with few parameters, the best algorithm and data structure, automated checks, docs review, no leftover files. Load before writing, editing or reviewing any code in this repo, and run its checklist before finishing a task.
---

# Clean code rules for OcarinaOs

These rules come from the owner (2026-12-12). They apply to C, assembly, Rust and the Makefile.

## 1. Names: write out full words, no abbreviations
Names must read like English. Don't shorten words, drop vowels, or use one-letter names.

| Wrong | Right |
|-------|-------|
| `buf`, `tmp`, `cnt`, `idx`, `len`, `ptr` | `buffer`, `temporary_value`, `count`, `index`, `length`, `pointer` (or better: what it points to) |
| `cfg`, `ctx`, `msg`, `pkt`, `addr` | `config`, `context`, `message`, `packet`, `address` |
| `wm_`, `fb_`, `kbd_`, `comp_` | `window_manager_`, `framebuffer_`, `keyboard_`, `compositor_` |
| `px`, `py`, `pw`, `ph` | `popup_x`, `popup_y`, `popup_width`, `popup_height` |
| `i`, `j` loop counters | `window_index`, `row`, `column`: say what is counted |
| `init_kbd()`, `get_proc()` | `keyboard_initialize()`, `process_find_by_id()` |

**Allowed exceptions.** These stay as they are:
- **Hardware and spec acronyms**: names defined by the Intel/AMD manuals, a standard or a file format, written as the spec
  writes them. Examples: `GDT`, `IDT`, `TSS`, `IRQ`, `PIC`, `PIT`, `APIC`, `MSR`, `PCI`, `ACPI`, `UEFI`, `ATA`, `AHCI`,
  `NVMe`, `TCP`, `IP`, `DHCP`, `ELF`, `PE`, `NT`, `VFS`, `MMIO`, `DMA`, `CPU`, `GPU`, `RGB`, `UTF8`.
- **External ABI names**: anything the Linux, NT or Mach ABI defines must match it exactly, for example `sys_mmap`,
  `st_size`, `O_RDONLY`, `NtCreateFile`, `HANDLE`, `errno` values. Don't rename them.
- Names from imported third-party code such as `stb_truetype.h` and `limine.h`. Don't edit vendored files.

If you aren't sure whether something counts as an exception, write it out in full.

**Existing code.** Rename abbreviated names in every function you touch. Rename callers in the same change so the build
stays green. Don't mix a big rename with a behaviour change in one commit: do the rename commit first.

Style: C uses `snake_case` for functions and variables, `UPPER_SNAKE_CASE` for constants and macros, and `snake_case_t`
for types. Rust uses its standard conventions (`snake_case`, `CamelCase` types, `UPPER_SNAKE_CASE` constants).
Prefix public functions with their subsystem's full name: `virtual_filesystem_open`, `scheduler_yield`.

## 2. No dead code
- Every function, variable, parameter, macro, struct field, include, file and asset must be used.
- If it's unused, delete it. Don't comment it out and don't `#if 0` it. Git keeps the history.
- Build warnings `-Wunused-function`, `-Wunused-variable`, `-Wunused-parameter` and `-Wunused-const-variable` count as
  bugs. Fix them by deleting the code or by actually using it.
- When you remove the last caller of a function, remove the function too, then repeat for whatever that function used.

## 3. Comments and docs
- In code, use **at most one line** per comment. It should explain *why*, not *what*.
- Longer explanations go in `docs/<topic>.md`. Link to them from code when useful: `/* see docs/virtual-memory.md */`.
- No commented-out code, no `TODO` without a matching item in `docs/roadmap.md`, no ASCII-art banners.

## 4. Structure
- One function does one thing. If you need "and" to describe it, split it.
- No magic numbers. Use named constants (`#define PAGE_SIZE 4096`, `enum`), except trivial `0` and `1`.
- No copy-pasted blocks. Extract a function the second time code repeats.
- Check every error return. In the kernel, never ignore a failed allocation.
- Resource budget: no busy-wait or spin-poll loops, block on wait queues instead. Keep static buffers small and allocate
  lazily.
- **Small functions, few parameters (owner, 2026-12-13).** A function takes **at most 4 parameters**; 5 or more means it
  does too much or the values belong together: split the function or pass one struct (`const framebuffer_rectangle_t *`).
  Aim for functions that fit on one screen (about 40 lines) and at most 3 levels of nesting; use early returns.
  External ABI signatures (syscalls, Linux shim callbacks, NT calls) are exempt because their shape is fixed.
- **One folder per logical element (owner, 2026-12-18).** One folder holds one subsystem or topic, and every logical
  element inside it gets its own subfolder, at every depth: a protocol (`net/ipv4/dhcp/`, `net/ipv4/icmp/`), a driver
  (`drivers/network/intel/e1000e/`, `drivers/storage/nvme/`), a filesystem (`vfs/disk_filesystems/fat/`), a feature with
  its own files (`compatibility/linux/file/pipe/`, `mm/reclaim/swap/`). Only the core of the topic stays at the folder
  top (`net/ipv4/ipv4.c`, `drivers/usb/usb.c`). Split as soon as a folder mixes elements, not only past about 20 files.
  A new file goes into its element's folder (make one if it is new), never dumped at a parent. Userspace
  (`distribution/`) and tools follow the same rule. The layout follows [docs/architecture.md](../../../docs/architecture.md). Includes: another folder's header by its path from
  `kernel/` (`#include "mm/heap/heap.h"`), the same folder's by name, never `../`. The kernel builds with `-Ikernel` only.

## 5. Algorithms and data structures (owner, 2026-12-13)
Always pick the best known algorithm and data structure for the job, and check this in every review.
- **No linear scan where it can grow.** Lookups by key use a hash table (`O(1)`), ordered data a balanced tree, radix
  tree or interval tree (`O(log n)`), priority/time order a heap or timer wheel. Linear `O(n)` is fine only for small
  fixed bounds (write the bound as a named constant). `O(n²)` needs a written reason.
- **Look it up first:** use what Linux, FreeBSD or the research literature uses for the same problem (EEVDF for
  scheduling, buddy + slab for memory, radix/xarray for page caches, red-black or maple trees for address spaces,
  hashed dentry caches, ordered journals, extents instead of block lists). Name the choice and its complexity in the
  subsystem doc in `docs/`.
- **Storage and files too:** extent trees and B-trees for on-disk data, content hashes for deduplication, page cache
  sharing for installed programs and libraries.
- Think about memory as well as time: bounded caches, lazy allocation, no per-object waste in hot structures.
- When code you touch uses a weak algorithm, fix it or add a backlog ticket with the better choice.

## 6. Automated checks and agents
- Let tools find bugs before people do: the compiler warnings, `make analyze` (GCC `-fanalyzer`, cppcheck, Sparse,
  function shape; baselines in `tools/analyze/baseline/`, `make analyze-update` only after fixing), UBSAN in the smoke test (step 16), the leak test, and `make fuzz-smoke` for parsers of untrusted data (filesystems,
  partition tables, network input, ioctls). New warnings from any of them count as bugs (0-warning ratchet).
- Rust code: `cargo clippy -- -D warnings`, `miri` for unsafe code, `cargo fuzz` for parsers.
- **Agents:** give small, well-defined jobs (docs, mockups, test logs, narrow reviews, tooling) to a cheaper model
  (Sonnet or Haiku). Keep kernel code, concurrency, memory management and security-sensitive parsing on the strongest
  model. Every agent's work is checked: `make test`, the automated checks, then a review before merge.
- **Agent token budget (owner, 2026-12-13):** stay inside your ticket. Read only the files you change and the
  functions you call (`grep -n` first, then `Read` with offset and limit); never read whole large files, the whole
  `docs/` tree or unrelated subsystems. Read test logs with `grep` for `FAIL`/`PASS` lines, not whole. Run `make test`
  once at the end and after a real fix, not after every edit; build with `make` while you iterate. Keep reports short:
  commits, ticket status, test result, risks.

## 7. Finish checklist (run before saying a task is done)
1. `make test` prints `ALL TESTS PASSED` (build with 0 warnings, all QEMU boot steps).
2. Diff review: there are no abbreviated new names, no unused code, no multi-line comments, no function with more than
   4 parameters, no linear scan or quadratic loop where a better algorithm fits (section 5), and every new file sits in
   its topic's folder with `kernel/`-rooted includes (section 4).
   `make analyze` reports no new warnings once it exists.
3. Review `docs/`: update every doc your change affects, delete docs that are out of date, and keep `docs/README.md`'s index current.
4. Delete garbage: temp files, logs, screenshots, test images, scratch scripts and stale worktrees.
   `git status` must show only intended changes.
5. Mark ticket status in `docs/backlog.md`: check every ticket (wave tables and audit sections) against your work and mark the ones you touched `✅ Done <date> (<branch>)` or `🟡 Partly done <date> (<branch>): <what remains>`.
6. Update `CREDITS.md` when third-party code, data, fonts, icons, voices or binaries come in or leave (author, license, required attribution).
