---
name: clean-code
description: OcarinaOs code rules — full names (no abbreviations), no dead code, one-line comments, docs review, no leftover files. Load before writing, editing or reviewing any code in this repo, and run its checklist before finishing a task.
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

## 5. Finish checklist (run before saying a task is done)
1. `make test` prints `ALL TESTS PASSED` (build with 0 warnings, all QEMU boot steps).
2. Diff review: there are no abbreviated new names, no unused code, and no multi-line comments.
3. Review `docs/`: update every doc your change affects, delete docs that are out of date, and keep `docs/README.md`'s index current.
4. Delete garbage: temp files, logs, screenshots, test images, scratch scripts and stale worktrees.
   `git status` must show only intended changes.
5. Mark ticket status in `docs/backlog.md`: check every ticket (wave tables and audit sections) against your work and mark the ones you touched `✅ Done <date> (<branch>)` or `🟡 Partly done <date> (<branch>): <what remains>`.
6. Update `CREDITS.md` when third-party code, data, fonts, icons, voices or binaries come in or leave (author, license, required attribution).
