# Language choice: C vs Rust vs Zig vs C++

Question: should OcarinaOs (or parts of it) be written in Rust or another language instead of C,
given the goals of low RAM and CPU use and running Windows and Linux games?

## Decision (owner, 2026-12-12)
**Rust** for the desktop (Ocarina UI toolkit, compositor, shell apps) and for every new subsystem.
The existing C kernel core stays in C until it is touched for other reasons.

## Short answer
**Hybrid, step by step: keep the existing C core and write new subsystems in Rust (`no_std`), linked into the same kernel.**
Do not do a big-bang rewrite. About 44k lines of working C (boot, paging, syscalls) would take months to redo, with no
user-visible gain.

## Resource use: language is not the deciding factor
C, Rust, Zig and C++ all compile to native code with no garbage collector and no runtime. RAM and CPU use come from
**design** (allocators, page cache, blocking vs polling, data-structure sizes), not from the language.
Rust-specific size risks and how to avoid them:
- `core::fmt` adds tens of KB. Use our own small writer for kernel logs.
- Generic monomorphization duplicates code. Prefer `&dyn`/non-generic code in cold paths.
- Release profile: `panic = "abort"`, `opt-level = "s"`, `lto = true`, `codegen-units = 1`.

With these settings a Rust `no_std` component is within a few percent of equivalent C.

## Comparison
| | C (current) | Rust | Zig | C++ |
|---|---|---|---|---|
| Memory safety | None | Compile-time (borrow checker); `unsafe` only at hardware/FFI edges | Runtime checks in safe builds, no borrow checker | Same as C in kernel mode |
| Kernel precedent | Linux, BSDs, NT | Rust-for-Linux (in mainline since 6.1, GPU drivers like Nova/Asahi AGX), Redox, Asterinas (Linux-ABI-compatible kernel), Windows kernel components | Hobby kernels only | Fuchsia/Zircon, SerenityOS |
| Language stability | Stable | Stable; `x86_64-unknown-none` target works on stable | Pre-1.0, breaking changes every release | Stable |
| C interop | — | Good (`extern "C"`, bindgen/cbindgen) | Excellent (imports C headers directly) | Excellent |
| Fit for this project | Existing code | **Best for new, risky code** | Tempting, but churn risk | No clear gain |

Why safety matters here: Microsoft and Chromium report that about 70% of their serious security bugs are
memory-safety bugs. This project already hit bugs that types would have caught, for example the PTE mask that kept the
NX bit. A `PhysAddr`/`VirtAddr` newtype makes that class of mistake impossible.

## What to write in Rust first (highest bug risk, clear interfaces)
1. **Binary loaders** (ELF, PE, Mach-O): they parse untrusted files.
2. **Filesystems** (ext4, FAT, NTFS read): they parse untrusted disks. This is phase H5.
3. **Syscall argument validation**: copying user pointers in and out safely.
4. **Network stack**, then new drivers (virtio-blk, virtio-gpu 3D, NVMe).
5. **Userspace desktop apps** (shell, File Explorer). Rust here also gives access to existing crates, for example
   `tiny-skia` for 2D drawing and `fontdue` for fonts.

Keep in C/asm: boot glue, interrupt and syscall entry stubs, context switch, and existing working subsystems until we
touch them for other reasons.

## What language does not change
Wine, Mesa, DXVK, SDL and glibc are C/C++ programs that run **on top of** the OS. The kernel language doesn't affect
them. What matters is how exact our Linux ABI is.

## Integration plan (when we start)
- Rust is installed on the Windows host, but the build runs in WSL, so install `rustup` in WSL as well. Then
  `rustup target add x86_64-unknown-none x86_64-unknown-linux-gnu`. One crate `kernel-rs/` builds a `staticlib`, which Make links into
  `ocarina.elf`.
- Match the C ABI and code model: no SSE (soft-float target), no red zone, `-C code-model=kernel`,
  `-C relocation-model=static`. Check this with `readelf` before the first merge.
- Exported functions use `#[no_mangle] extern "C"`. Generate the C header with `cbindgen`.
- `#[panic_handler]` prints to serial and halts. The global allocator wraps `kmalloc`/`kfree`.

## Costs
- Owner and contributors need to learn Rust.
- Two toolchains in the build.
- The `unsafe` FFI boundary needs care.
