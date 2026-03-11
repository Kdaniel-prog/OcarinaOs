Show the current development status of OcarinaOs.

Read and summarize:
1. README.md phase table — which phases are done vs pending
2. List all source files under kernel/ and hal/ with a one-line description of what each does
3. Count implemented syscalls: grep for `table[` in kernel/linux/syscalls.c and kernel/windows/nt_syscalls.c
4. List what the next phase (Phase 5: IPC Bridge, VFS, drivers) needs:
   - VFS layer (virtual filesystem, mount points, open/read/write through VFS)
   - IPC bridge (POSIX fd <-> HANDLE, signal <-> APC, mmap <-> MapView)
   - Driver model (character devices, block devices)
   - `/proc` and `/dev` pseudo-filesystems
5. Suggest the best first task to start Phase 5

Format output as a clear summary the developer can act on.
