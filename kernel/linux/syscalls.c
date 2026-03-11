#include "syscall.h"
#include "fd.h"
#include "../../hal/serial.h"
#include "../../hal/per_cpu.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/vfs/vfs.h"
#include <stdint.h>
#include <stddef.h>

// ── MSR helpers (duplicated here to avoid header pollution) ───────────────────

static inline void wrmsr_sc(uint32_t msr, uint64_t val) {
    __asm__ volatile ("wrmsr" :: "c"(msr), "a"((uint32_t)val), "d"((uint32_t)(val >> 32)));
}
static inline uint64_t rdmsr_sc(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
#define MSR_FS_BASE        0xC0000100
#define MSR_KERNEL_GS_BASE 0xC0000102

// ── Errno constants ───────────────────────────────────────────────────────────
#define EPERM    1
#define ENOENT   2
#define EBADF    9
#define EAGAIN   11
#define ENOMEM   12
#define EFAULT   14
#define EBUSY    16
#define EINVAL   22
#define ESPIPE   29
#define ENOSYS   38

// ── Process helpers ───────────────────────────────────────────────────────────

static inline process_t *current_proc(void) {
    thread_t *t = sched_current();
    return t ? t->process : NULL;
}

static inline fd_table_t *current_fdt(void) {
    process_t *p = current_proc();
    return p ? (fd_table_t *)p->pdata.linux.fdt : NULL;
}

// ── Page size ─────────────────────────────────────────────────────────────────
#define PAGE_SIZE 4096ULL

static inline uint64_t page_align_up(uint64_t v) {
    return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

// ── 0: read ───────────────────────────────────────────────────────────────────
static int64_t sys_read(uint64_t fd_n, uint64_t buf, uint64_t count,
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;
    if (fe->type == FD_STDIN) return -EAGAIN;
    if (fe->type == FD_VFS && fe->vnode) {
        int64_t n = vfs_read(fe->vnode, (void *)buf, (uint64_t)fe->offset, count);
        if (n > 0) fe->offset += n;
        return n;
    }
    (void)buf; (void)count;
    return -EBADF;
}

// ── 1: write ──────────────────────────────────────────────────────────────────
static int64_t sys_write(uint64_t fd_n, uint64_t buf, uint64_t count,
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    if (fe->type == FD_SERIAL) {
        const char *p = (const char *)buf;
        for (uint64_t i = 0; i < count; i++) serial_putc(p[i]);
        return (int64_t)count;
    }
    if (fe->type == FD_VFS && fe->vnode) {
        int64_t n = vfs_write(fe->vnode, (const void *)buf,
                              (uint64_t)fe->offset, count);
        if (n > 0) fe->offset += n;
        return n;
    }
    return -EBADF;
}

// ── 2: open ───────────────────────────────────────────────────────────────────
static int64_t sys_open(uint64_t path_va, uint64_t flags,
                        uint64_t mode __attribute__((unused)),
                        uint64_t a4   __attribute__((unused)),
                        uint64_t a5   __attribute__((unused)),
                        uint64_t a6   __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;

    const char *path = (const char *)path_va;
    int vfs_flags = (int)(flags & 3);   /* O_RDONLY=0, O_WRONLY=1, O_RDWR=2 */
    vnode_t *vn = NULL;
    int r = vfs_open(path, vfs_flags, &vn);
    if (r < 0) return -ENOENT;

    int fd = fd_alloc(fdt, FD_VFS, (uint32_t)flags);
    if (fd < 0) { vfs_close(vn); return -ENOMEM; }

    fd_entry_t *fe = fd_get(fdt, fd);
    fe->vnode  = vn;
    fe->offset = 0;
    return (int64_t)fd;
}

// ── 3: close ─────────────────────────────────────────────────────────────────
static int64_t sys_close(uint64_t fd_n,
                         uint64_t a2 __attribute__((unused)),
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;
    fd_entry_t *fe = fd_get(fdt, (int)fd_n);
    if (!fe) return -EBADF;
    if (fe->type == FD_VFS && fe->vnode) vfs_close(fe->vnode);
    fd_free(fdt, (int)fd_n);
    return 0;
}

// ── 8: lseek ─────────────────────────────────────────────────────────────────
static int64_t sys_lseek(uint64_t fd_n, uint64_t offset, uint64_t whence,
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    (void)fd_n; (void)offset; (void)whence;
    return -ESPIPE;
}

// ── 9: mmap ───────────────────────────────────────────────────────────────────
// Supports anonymous private mappings (MAP_ANONYMOUS | MAP_PRIVATE).
#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_ANONYMOUS  0x20
#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

static int64_t sys_mmap(uint64_t addr __attribute__((unused)),
                        uint64_t length, uint64_t prot,
                        uint64_t flags, uint64_t fd_n,
                        uint64_t offset __attribute__((unused))) {
    if (!(flags & MAP_ANONYMOUS)) return -EINVAL;
    if (fd_n != (uint64_t)-1 && fd_n != 0) return -EINVAL;
    if (length == 0) return -EINVAL;

    process_t *proc = current_proc();
    if (!proc) return -ENOMEM;

    uint64_t num_pages = (uint64_t)((page_align_up(length)) / PAGE_SIZE);
    uint64_t virt      = proc->pdata.linux.mmap_next - num_pages * PAGE_SIZE;
    virt &= ~(PAGE_SIZE - 1);

    uint64_t vmm_flags = VMM_USER | VMM_NX;
    if (prot & PROT_WRITE) vmm_flags |= VMM_WRITABLE;
    if (prot & PROT_EXEC)  vmm_flags &= ~VMM_NX;

    for (uint64_t i = 0; i < num_pages; i++) {
        void *phys = pmm_alloc();
        if (!phys) return -ENOMEM;
        uint64_t v = virt + i * PAGE_SIZE;
        vmm_map_page(proc->pagemap, v, (uint64_t)phys, vmm_flags);
        // Zero through HHDM
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }

    proc->pdata.linux.mmap_next = virt;
    return (int64_t)virt;
}

// ── 10: mprotect (stub – always succeed) ─────────────────────────────────────
static int64_t sys_mprotect(uint64_t a1 __attribute__((unused)),
                            uint64_t a2 __attribute__((unused)),
                            uint64_t a3 __attribute__((unused)),
                            uint64_t a4 __attribute__((unused)),
                            uint64_t a5 __attribute__((unused)),
                            uint64_t a6 __attribute__((unused))) {
    return 0;
}

// ── 11: munmap (unmap pages; physical pages are leaked for now) ───────────────
static int64_t sys_munmap(uint64_t addr, uint64_t length,
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    process_t *proc = current_proc();
    if (!proc) return -EINVAL;
    uint64_t num_pages = page_align_up(length) / PAGE_SIZE;
    for (uint64_t i = 0; i < num_pages; i++) {
        vmm_unmap_page(proc->pagemap, addr + i * PAGE_SIZE);
    }
    return 0;
}

// ── 12: brk ───────────────────────────────────────────────────────────────────
static int64_t sys_brk(uint64_t new_brk,
                       uint64_t a2 __attribute__((unused)),
                       uint64_t a3 __attribute__((unused)),
                       uint64_t a4 __attribute__((unused)),
                       uint64_t a5 __attribute__((unused)),
                       uint64_t a6 __attribute__((unused))) {
    process_t *proc = current_proc();
    if (!proc) return -ENOMEM;

    uint64_t cur = proc->pdata.linux.brk_current;

    if (new_brk == 0) return (int64_t)cur;   // brk(0) = query

    if (new_brk <= proc->pdata.linux.brk_start) return (int64_t)cur;

    if (new_brk > cur) {
        // Extend heap: map new pages
        uint64_t old_page_end = page_align_up(cur);
        uint64_t new_page_end = page_align_up(new_brk);
        for (uint64_t v = old_page_end; v < new_page_end; v += PAGE_SIZE) {
            void *phys = pmm_alloc();
            if (!phys) return (int64_t)cur;   // OOM: return old brk
            vmm_map_page(proc->pagemap, v, (uint64_t)phys,
                         VMM_USER | VMM_WRITABLE | VMM_NX);
            uint64_t *kv = phys_to_virt((uint64_t)phys);
            for (int j = 0; j < 512; j++) kv[j] = 0;
        }
    } else {
        // Shrink heap: unmap pages
        uint64_t old_page_end = page_align_up(cur);
        uint64_t new_page_end = page_align_up(new_brk);
        for (uint64_t v = new_page_end; v < old_page_end; v += PAGE_SIZE) {
            vmm_unmap_page(proc->pagemap, v);
        }
    }

    proc->pdata.linux.brk_current = new_brk;
    return (int64_t)new_brk;
}

// ── 13: rt_sigaction (stub) ───────────────────────────────────────────────────
static int64_t sys_rt_sigaction(uint64_t a1 __attribute__((unused)),
                                uint64_t a2 __attribute__((unused)),
                                uint64_t a3 __attribute__((unused)),
                                uint64_t a4 __attribute__((unused)),
                                uint64_t a5 __attribute__((unused)),
                                uint64_t a6 __attribute__((unused))) {
    return 0;
}

// ── 14: rt_sigprocmask (stub) ─────────────────────────────────────────────────
static int64_t sys_rt_sigprocmask(uint64_t a1 __attribute__((unused)),
                                  uint64_t a2 __attribute__((unused)),
                                  uint64_t a3 __attribute__((unused)),
                                  uint64_t a4 __attribute__((unused)),
                                  uint64_t a5 __attribute__((unused)),
                                  uint64_t a6 __attribute__((unused))) {
    return 0;
}

// ── 16: ioctl ────────────────────────────────────────────────────────────────
#define TCGETS 0x5401
static int64_t sys_ioctl(uint64_t fd_n, uint64_t request,
                         uint64_t arg __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;
    if (request == TCGETS && fe->type == FD_SERIAL) return 0;
    return -EINVAL;
}

// ── 20: writev ────────────────────────────────────────────────────────────────
typedef struct { uint64_t iov_base; uint64_t iov_len; } iovec_t;

static int64_t sys_writev(uint64_t fd_n, uint64_t iov_ptr, uint64_t iovcnt,
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe || fe->type != FD_SERIAL) return -EBADF;

    const iovec_t *iov = (const iovec_t *)iov_ptr;
    int64_t total = 0;
    for (uint64_t i = 0; i < iovcnt; i++) {
        const char *p = (const char *)iov[i].iov_base;
        for (uint64_t j = 0; j < iov[i].iov_len; j++) serial_putc(p[j]);
        total += (int64_t)iov[i].iov_len;
    }
    return total;
}

// ── 24: sched_yield ───────────────────────────────────────────────────────────
static int64_t sys_sched_yield(uint64_t a1 __attribute__((unused)),
                               uint64_t a2 __attribute__((unused)),
                               uint64_t a3 __attribute__((unused)),
                               uint64_t a4 __attribute__((unused)),
                               uint64_t a5 __attribute__((unused)),
                               uint64_t a6 __attribute__((unused))) {
    sched_yield();
    return 0;
}

// ── 35: nanosleep (stub – just yield once) ────────────────────────────────────
static int64_t sys_nanosleep(uint64_t a1 __attribute__((unused)),
                             uint64_t a2 __attribute__((unused)),
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) {
    sched_yield();
    return 0;
}

// ── 39: getpid ────────────────────────────────────────────────────────────────
static int64_t sys_getpid(uint64_t a1 __attribute__((unused)),
                          uint64_t a2 __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    process_t *p = current_proc();
    return p ? (int64_t)p->pid : 1;
}

// ── 40: getppid ───────────────────────────────────────────────────────────────
static int64_t sys_getppid(uint64_t a1 __attribute__((unused)),
                           uint64_t a2 __attribute__((unused)),
                           uint64_t a3 __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    return 0;  // init is parent of all
}

// ── 60: exit / 231: exit_group ────────────────────────────────────────────────
static int64_t sys_exit(uint64_t code __attribute__((unused)),
                        uint64_t a2 __attribute__((unused)),
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    thread_exit();
    __builtin_unreachable();
}

// ── 63: uname ────────────────────────────────────────────────────────────────
typedef struct {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
} utsname_t;

static void str_copy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int64_t sys_uname(uint64_t buf,
                         uint64_t a2 __attribute__((unused)),
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    utsname_t *u = (utsname_t *)buf;
    str_copy(u->sysname,    "OcarinaOs", 65);
    str_copy(u->nodename,   "ocarina",   65);
    str_copy(u->release,    "0.3.0",     65);
    str_copy(u->version,    "#1",        65);
    str_copy(u->machine,    "x86_64",    65);
    str_copy(u->domainname, "(none)",    65);
    return 0;
}

// ── 72: fcntl (stub) ──────────────────────────────────────────────────────────
#define F_GETFL 3
#define F_SETFL 4
static int64_t sys_fcntl(uint64_t fd_n, uint64_t cmd,
                         uint64_t arg __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;
    if (cmd == F_GETFL) return (int64_t)fe->flags;
    if (cmd == F_SETFL) { fe->flags = (uint32_t)arg; return 0; }
    return -EINVAL;
}

// ── 78: gettimeofday (stub) ───────────────────────────────────────────────────
typedef struct { int64_t tv_sec; int64_t tv_usec; } timeval_t;

static int64_t sys_gettimeofday(uint64_t tv, uint64_t tz __attribute__((unused)),
                                uint64_t a3 __attribute__((unused)),
                                uint64_t a4 __attribute__((unused)),
                                uint64_t a5 __attribute__((unused)),
                                uint64_t a6 __attribute__((unused))) {
    if (tv) {
        timeval_t *t = (timeval_t *)tv;
        t->tv_sec  = 0;
        t->tv_usec = 0;
    }
    return 0;
}

// ── 102/104/107/108/110/111: uid/gid getters ──────────────────────────────────
static int64_t sys_getuid(uint64_t a1 __attribute__((unused)),
                          uint64_t a2 __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    process_t *p = current_proc();
    return p ? (int64_t)p->pdata.linux.uid : 0;
}
static int64_t sys_getgid(uint64_t a1 __attribute__((unused)),
                          uint64_t a2 __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    process_t *p = current_proc();
    return p ? (int64_t)p->pdata.linux.gid : 0;
}
#define sys_geteuid  sys_getuid
#define sys_getegid  sys_getgid
static int64_t sys_getpgrp(uint64_t a1 __attribute__((unused)),
                           uint64_t a2 __attribute__((unused)),
                           uint64_t a3 __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) { return 0; }

// ── 131: sigaltstack (stub) ───────────────────────────────────────────────────
static int64_t sys_sigaltstack(uint64_t a1 __attribute__((unused)),
                               uint64_t a2 __attribute__((unused)),
                               uint64_t a3 __attribute__((unused)),
                               uint64_t a4 __attribute__((unused)),
                               uint64_t a5 __attribute__((unused)),
                               uint64_t a6 __attribute__((unused))) {
    return 0;
}

// ── 158: arch_prctl ───────────────────────────────────────────────────────────
#define ARCH_SET_GS  0x1001
#define ARCH_SET_FS  0x1002
#define ARCH_GET_FS  0x1003
#define ARCH_GET_GS  0x1004

static int64_t sys_arch_prctl(uint64_t code, uint64_t addr,
                              uint64_t a3 __attribute__((unused)),
                              uint64_t a4 __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) {
    switch ((int)code) {
        case ARCH_SET_FS:
            wrmsr_sc(MSR_FS_BASE, addr);
            return 0;
        case ARCH_GET_FS:
            *(uint64_t *)addr = rdmsr_sc(MSR_FS_BASE);
            return 0;
        case ARCH_SET_GS:
            // Sets the user GS base (takes effect after next swapgs in sysretq path)
            wrmsr_sc(MSR_KERNEL_GS_BASE, addr);
            return 0;
        case ARCH_GET_GS:
            *(uint64_t *)addr = rdmsr_sc(MSR_KERNEL_GS_BASE);
            return 0;
        default:
            return -EINVAL;
    }
}

// ── 186: gettid ───────────────────────────────────────────────────────────────
static int64_t sys_gettid(uint64_t a1 __attribute__((unused)),
                          uint64_t a2 __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    thread_t *t = sched_current();
    return t ? (int64_t)t->tid : 1;
}

// ── 218: set_tid_address ──────────────────────────────────────────────────────
static int64_t sys_set_tid_address(uint64_t tidptr __attribute__((unused)),
                                   uint64_t a2 __attribute__((unused)),
                                   uint64_t a3 __attribute__((unused)),
                                   uint64_t a4 __attribute__((unused)),
                                   uint64_t a5 __attribute__((unused)),
                                   uint64_t a6 __attribute__((unused))) {
    thread_t *t = sched_current();
    return t ? (int64_t)t->tid : 1;
}

// ── 228: clock_gettime (stub) ─────────────────────────────────────────────────
typedef struct { int64_t tv_sec; int64_t tv_nsec; } timespec_t;

static int64_t sys_clock_gettime(uint64_t clkid __attribute__((unused)),
                                 uint64_t tp,
                                 uint64_t a3 __attribute__((unused)),
                                 uint64_t a4 __attribute__((unused)),
                                 uint64_t a5 __attribute__((unused)),
                                 uint64_t a6 __attribute__((unused))) {
    if (tp) {
        timespec_t *t = (timespec_t *)tp;
        t->tv_sec  = 0;
        t->tv_nsec = 0;
    }
    return 0;
}

// ── 257: openat ───────────────────────────────────────────────────────────────
// openat(dirfd, path, flags, mode)
// dirfd is ignored (we have no cwd yet; all paths are absolute from VFS root)
static int64_t sys_openat(uint64_t dirfd __attribute__((unused)),
                           uint64_t path_va, uint64_t flags,
                           uint64_t mode,
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    return sys_open(path_va, flags, mode, 0, 0, 0);
}

// ── Registration ──────────────────────────────────────────────────────────────

typedef int64_t (*syscall_fn_t)(uint64_t, uint64_t, uint64_t,
                                uint64_t, uint64_t, uint64_t);

void linux_register_syscalls(syscall_fn_t *table, int max) {
    (void)max;
    table[0]   = sys_read;
    table[1]   = sys_write;
    table[2]   = sys_open;
    table[3]   = sys_close;
    table[8]   = sys_lseek;
    table[9]   = sys_mmap;
    table[10]  = sys_mprotect;
    table[11]  = sys_munmap;
    table[12]  = sys_brk;
    table[13]  = sys_rt_sigaction;
    table[14]  = sys_rt_sigprocmask;
    table[16]  = sys_ioctl;
    table[20]  = sys_writev;
    table[24]  = sys_sched_yield;
    table[35]  = sys_nanosleep;
    table[39]  = sys_getpid;
    table[40]  = sys_getppid;
    table[60]  = sys_exit;
    table[63]  = sys_uname;
    table[72]  = sys_fcntl;
    table[78]  = sys_gettimeofday;
    table[102] = sys_getuid;
    table[104] = sys_getgid;
    table[107] = sys_getuid;    // geteuid
    table[108] = sys_getgid;    // getegid
    table[110] = sys_getppid;   // getppid (dup)
    table[111] = sys_getpgrp;
    table[131] = sys_sigaltstack;
    table[158] = sys_arch_prctl;
    table[186] = sys_gettid;
    table[218] = sys_set_tid_address;
    table[228] = sys_clock_gettime;
    table[231] = sys_exit;      // exit_group
    table[257] = sys_openat;
}
