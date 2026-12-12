#include "syscall.h"
#include "fd.h"
#include "unix_socket.h"
#include "pipe.h"
#include "platform/serial.h"
#include "cpu/per_cpu.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/linux/elf_loader.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/net/socket/socket.h"
#include "../../kernel/net/tcp/tcp.h"
#include "../../kernel/net/core/net.h"
#include <stdint.h>
#include <stddef.h>

/* PIT tick counter — defined in kernel/core/main.c */
extern volatile uint64_t tick_count;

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
#define EPERM        1
#define ENOENT       2
#define ECHILD       10
#define EBADF        9
#define EAGAIN       11
#define ENOMEM       12
#define EFAULT       14
#define EBUSY        16
#define EINVAL       22
#define ESPIPE       29
#define ENOSYS       38
#define ECONNREFUSED    111
#define ETIMEDOUT       110
#define ENOTCONN        107
#define EAFNOSUPPORT    97
#define EPROTONOSUPPORT 93
#define EADDRINUSE      98
#define EALREADY        114
#define EINPROGRESS     115
#define EISCONN         106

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
    if (fe->type == FD_SOCK && fe->socket) {
        unix_sock_t *s = (unix_sock_t *)fe->socket;
        if (s->state != SOCK_ST_CONNECTED) return -EBADF;
        int n = unix_rx_pop(s, (uint8_t *)buf, (uint32_t)count);
        return n > 0 ? (int64_t)n : -EAGAIN;
    }
    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        if (!s->pcb) return -ENOTCONN;
        net_tick();
        int n = tcp_read(s->pcb, (uint8_t *)buf, (uint32_t)count);
        return n > 0 ? (int64_t)n : -EAGAIN;
    }
    if (fe->type == FD_PIPE && fe->pipe && !fe->pipe_write) {
        pipe_t *p = (pipe_t *)fe->pipe;
        int n = pipe_pop(p, (uint8_t *)buf, (uint32_t)count);
        if (n > 0) return (int64_t)n;
        if (p->wr_closed) return 0;   /* EOF — writer closed */
        return -EAGAIN;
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
    if (fe->type == FD_SOCK && fe->socket) {
        unix_sock_t *s = (unix_sock_t *)fe->socket;
        if (s->state != SOCK_ST_CONNECTED || !s->peer) return -EBADF;
        int n = unix_rx_push(s->peer, (const uint8_t *)buf, (uint32_t)count);
        return n > 0 ? (int64_t)n : -EAGAIN;
    }
    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        if (!s->pcb || !tcp_established(s->pcb)) return -ENOTCONN;
        int n = tcp_write(s->pcb, (const uint8_t *)buf, (uint32_t)count);
        return n >= 0 ? (int64_t)n : -EAGAIN;
    }
    if (fe->type == FD_PIPE && fe->pipe && fe->pipe_write) {
        pipe_t *p = (pipe_t *)fe->pipe;
        if (p->rd_closed) return -EPERM;
        int n = pipe_push(p, (const uint8_t *)buf, (uint32_t)count);
        return n > 0 ? (int64_t)n : -EAGAIN;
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
    if (fe->type == FD_VFS     && fe->vnode)  vfs_close(fe->vnode);
    if (fe->type == FD_SOCK    && fe->socket) unix_sock_free((unix_sock_t *)fe->socket);
    if (fe->type == FD_NETSOCK && fe->inet)   net_sock_free(fe->inet);
    if (fe->type == FD_PIPE && fe->pipe) {
        if (fe->pipe_write) pipe_close_write((pipe_t *)fe->pipe);
        else                pipe_close_read ((pipe_t *)fe->pipe);
    }
    fd_free(fdt, (int)fd_n);
    return 0;
}

// ── 8: lseek ─────────────────────────────────────────────────────────────────
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

static int64_t sys_lseek(uint64_t fd_n, uint64_t offset, uint64_t whence,
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;
    if (fe->type == FD_VFS && fe->vnode) {
        int64_t off = (int64_t)offset;
        switch (whence) {
        case SEEK_SET: fe->offset = off; break;
        case SEEK_CUR: fe->offset += off; break;
        case SEEK_END: fe->offset = (int64_t)fe->vnode->size + off; break;
        default: return -EINVAL;
        }
        if (fe->offset < 0) fe->offset = 0;
        return fe->offset;
    }
    return -ESPIPE;
}

// ── 9: mmap ───────────────────────────────────────────────────────────────────
#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

/* Pick a virtual address: MAP_FIXED uses addr, otherwise allocate from mmap_next */
static uint64_t mmap_pick_virt(process_t *proc, uint64_t addr,
                                uint64_t flags, uint64_t num_pages) {
    if ((flags & MAP_FIXED) && addr) return addr;
    uint64_t v = proc->pdata.linux.mmap_next - num_pages * PAGE_SIZE;
    v &= ~(PAGE_SIZE - 1);
    proc->pdata.linux.mmap_next = v;
    return v;
}

static int64_t sys_mmap(uint64_t addr, uint64_t length, uint64_t prot,
                        uint64_t flags, uint64_t fd_n, uint64_t offset) {
    if (length == 0) return -EINVAL;

    process_t *proc = current_proc();
    if (!proc) return -ENOMEM;

    uint64_t vmm_flags = VMM_USER | VMM_NX;
    if (prot & PROT_WRITE) vmm_flags |= VMM_WRITABLE;
    if (prot & PROT_EXEC)  vmm_flags &= ~VMM_NX;

    uint64_t num_pages = page_align_up(length) / PAGE_SIZE;

    /* ── MAP_SHARED + file fd → map device physical pages (e.g. /dev/fb0) ── */
    if (!(flags & MAP_ANONYMOUS) && (flags & MAP_SHARED)) {
        fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
        if (!fe || fe->type != FD_VFS || !fe->vnode) {
            serial_puts("[mmap] SHARED: EBADF\n");
            return -EBADF;
        }
        if (!fe->vnode->ops || !fe->vnode->ops->mmap_phys) {
            serial_puts("[mmap] SHARED: no mmap_phys\n");
            return -EINVAL;
        }

        uint64_t phys_size = 0;
        uint64_t phys_base = fe->vnode->ops->mmap_phys(fe->vnode, offset, &phys_size);
        if (!phys_base) {
            serial_puts("[mmap] SHARED: phys_base=0\n");
            return -EINVAL;
        }
        if (length > phys_size) length = phys_size;
        num_pages = page_align_up(length) / PAGE_SIZE;

        uint64_t virt = mmap_pick_virt(proc, addr, flags, num_pages);
        for (uint64_t i = 0; i < num_pages; i++)
            vmm_map_page(proc->pagemap, virt + i * PAGE_SIZE,
                         phys_base + i * PAGE_SIZE, vmm_flags);
        serial_puts("[mmap] SHARED ok\n");
        return (int64_t)virt;
    }

    /* ── MAP_PRIVATE + file fd → copy file content into fresh pages ── */
    /* ld.so uses this to load PT_LOAD segments from shared library files */
    if (!(flags & MAP_ANONYMOUS) && (flags & MAP_PRIVATE)) {
        fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
        if (!fe || fe->type != FD_VFS || !fe->vnode) return -EBADF;

        uint64_t virt = mmap_pick_virt(proc, addr, flags, num_pages);
        for (uint64_t i = 0; i < num_pages; i++) {
            void *phys = pmm_alloc();
            if (!phys) return -ENOMEM;
            uint64_t v = virt + i * PAGE_SIZE;
            vmm_map_page(proc->pagemap, v, (uint64_t)phys, vmm_flags);
            uint64_t *kv = phys_to_virt((uint64_t)phys);
            for (int j = 0; j < 512; j++) kv[j] = 0;
            /* Fill from file at (offset + i*PAGE_SIZE) */
            uint64_t foff = offset + i * PAGE_SIZE;
            vfs_read(fe->vnode, kv, foff, PAGE_SIZE);
        }
        return (int64_t)virt;
    }

    /* ── Anonymous mapping ── */
    uint64_t virt = mmap_pick_virt(proc, addr, flags, num_pages);
    for (uint64_t i = 0; i < num_pages; i++) {
        void *phys = pmm_alloc();
        if (!phys) return -ENOMEM;
        uint64_t v = virt + i * PAGE_SIZE;
        vmm_map_page(proc->pagemap, v, (uint64_t)phys, vmm_flags);
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }
    return (int64_t)virt;
}

// ── 25: mremap (stub — return original address, pretend in-place) ─────────────
static int64_t sys_mremap(uint64_t old_addr, uint64_t old_size __attribute__((unused)),
                          uint64_t new_size __attribute__((unused)),
                          uint64_t mflags __attribute__((unused)),
                          uint64_t new_addr __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    /* Best-effort: don't move, just return old address.
     * glibc uses mremap for realloc of large malloc chunks. */
    return (int64_t)old_addr;
}

// ── 28: madvise (stub – always succeed) ──────────────────────────────────────
static int64_t sys_madvise(uint64_t a1 __attribute__((unused)),
                           uint64_t a2 __attribute__((unused)),
                           uint64_t a3 __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) { return 0; }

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
                         uint64_t arg,
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;
    if (request == TCGETS && fe->type == FD_SERIAL) return 0;
    if (fe->type == FD_VFS && fe->vnode && fe->vnode->ops && fe->vnode->ops->ioctl)
        return fe->vnode->ops->ioctl(fe->vnode, request, arg);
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
static int64_t sys_exit(uint64_t code,
                        uint64_t a2 __attribute__((unused)),
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    process_t *p = current_proc();
    if (p) p->exit_code = (int)(int64_t)code;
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

// ── 72: fcntl ─────────────────────────────────────────────────────────────────
#define F_DUPFD          0
#define F_GETFD          1
#define F_SETFD          2
#define F_GETFL          3
#define F_SETFL          4
#define F_DUPFD_CLOEXEC  1030
static int64_t sys_fcntl(uint64_t fd_n, uint64_t cmd,
                         uint64_t arg,
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    fd_entry_t *fe  = fd_get(fdt, (int)fd_n);
    if (!fe) return -EBADF;
    if (cmd == F_GETFL) return (int64_t)fe->flags;
    if (cmd == F_SETFL) { fe->flags = (uint32_t)arg; return 0; }
    if (cmd == F_GETFD) return 0;   /* FD_CLOEXEC not tracked yet */
    if (cmd == F_SETFD) return 0;
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
        /* Duplicate to the lowest fd >= arg */
        int start = (int)arg;
        for (int i = start; i < FD_MAX; i++) {
            if (!fd_get(fdt, i)) {
                fdt->entries[i] = fdt->entries[(int)fd_n];
                return (int64_t)i;
            }
        }
        return -ENOMEM;
    }
    return 0;   /* unknown cmds: succeed silently (Brave uses many) */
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

// ── 7: poll ───────────────────────────────────────────────────────────────────
// poll(struct pollfd *fds, nfds_t nfds, int timeout_ms)
// Checks a set of fds for readiness.  Yields to scheduler between retries.
// PIT runs at 100 Hz → 1 tick = 10 ms.

#define POLLIN  0x001
#define POLLOUT 0x004
#define POLLERR 0x008
#define POLLHUP 0x010

typedef struct {
    int32_t  fd;
    int16_t  events;
    int16_t  revents;
} pollfd_t;

static int64_t sys_poll(uint64_t fds_va, uint64_t nfds, uint64_t timeout_ms,
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    pollfd_t *fds = (pollfd_t *)fds_va;

    /* Convert timeout_ms to PIT ticks.  timeout_ms == (uint64_t)-1 → infinite. */
    uint64_t deadline = (uint64_t)-1;
    if ((int64_t)timeout_ms >= 0) {
        uint64_t ticks = (timeout_ms + 9) / 10;   /* round up to nearest tick */
        deadline = tick_count + ticks;
    }

    for (;;) {
        int ready = 0;
        for (uint64_t i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;

            fd_entry_t *fe = fd_get(current_fdt(), fds[i].fd);
            if (!fe) { fds[i].revents = (int16_t)POLLHUP; ready++; continue; }

            int r = 0;
            if (fe->type == FD_VFS && fe->vnode &&
                fe->vnode->ops && fe->vnode->ops->poll) {
                r = fe->vnode->ops->poll(fe->vnode, (int)fds[i].events);
            } else if (fe->type == FD_SOCK && fe->socket) {
                unix_sock_t *s = (unix_sock_t *)fe->socket;
                /* Listening socket: ready when accept queue non-empty */
                if (s->state == SOCK_ST_LISTENING) {
                    if ((fds[i].events & POLLIN) && s->aq_head != s->aq_tail) r |= POLLIN;
                } else if (s->state == SOCK_ST_CONNECTED) {
                    if ((fds[i].events & POLLIN)  && s->rx_head != s->rx_tail) r |= POLLIN;
                    if (fds[i].events & POLLOUT) r |= POLLOUT;
                }
            } else if (fe->type == FD_NETSOCK && fe->inet) {
                net_sock_t *ns = fe->inet;
                if (ns->pcb) {
                    if ((fds[i].events & POLLIN)  && tcp_rx_available(ns->pcb) > 0) r |= POLLIN;
                    if ((fds[i].events & POLLOUT) && tcp_established(ns->pcb))       r |= POLLOUT;
                }
            } else if (fe->type == FD_SERIAL) {
                if (fds[i].events & POLLOUT) r |= POLLOUT;
            } else if (fe->type == FD_PIPE && fe->pipe) {
                pipe_t *pp = (pipe_t *)fe->pipe;
                if (!fe->pipe_write) {
                    if ((fds[i].events & POLLIN) && pipe_readable(pp)) r |= POLLIN;
                } else {
                    if (fds[i].events & POLLOUT) r |= POLLOUT;
                }
            }

            fds[i].revents = (int16_t)r;
            if (r) ready++;
        }

        if (ready > 0) return (int64_t)ready;
        if (tick_count >= deadline) return 0;   /* timeout */
        sched_yield();
    }
}

// ── Socket syscalls ───────────────────────────────────────────────────────
//
// Supports AF_UNIX SOCK_STREAM (IPC) and AF_INET SOCK_STREAM (TCP).
//
// Syscall numbers (Linux x86_64):
//   41 socket, 42 connect, 43 accept, 44 sendto, 45 recvfrom,
//   48 shutdown, 49 bind, 50 listen

#define AF_UNIX    1
#define AF_INET    2
#define SOCK_STREAM 1
#define SOCK_DGRAM  2

/* O_NONBLOCK */
#define O_NONBLOCK 0x800

/* sockaddr_in layout (Linux-compatible) */
typedef struct {
    uint16_t sin_family;  /* AF_INET */
    uint16_t sin_port;    /* big-endian */
    uint32_t sin_addr;    /* big-endian */
    uint8_t  sin_zero[8];
} sockaddr_in_t;

/* sockaddr_un layout (Linux-compatible) */
typedef struct {
    uint16_t sun_family;
    char     sun_path[UNIX_PATH_MAX];
} sockaddr_un_t;

/* Helper: allocate a socket fd */
static int sock_fd_alloc(unix_sock_t *s) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -ENOMEM;
    int fd = fd_alloc(fdt, FD_SOCK, 0);
    if (fd < 0) return -ENOMEM;
    fd_entry_t *fe = fd_get(fdt, fd);
    fe->socket = s;
    return fd;
}

/* Helper: allocate a FD_NETSOCK fd */
static int netsock_fd_alloc(net_sock_t *s) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -ENOMEM;
    int fd = fd_alloc(fdt, FD_NETSOCK, 0);
    if (fd < 0) return -ENOMEM;
    fd_entry_t *fe = fd_get(fdt, fd);
    fe->inet = s;
    return fd;
}

// ── 41: socket ───────────────────────────────────────────────────────────
static int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t proto,
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    (void)proto;
    /* Strip SOCK_NONBLOCK / SOCK_CLOEXEC flags */
    uint64_t stype = type & 0xFF;

    if (domain == AF_UNIX) {
        if (stype != SOCK_STREAM) return -EPROTONOSUPPORT;
        unix_sock_t *s = unix_sock_alloc();
        if (!s) return -ENOMEM;
        int fd = sock_fd_alloc(s);
        if (fd < 0) { unix_sock_free(s); return fd; }
        return (int64_t)fd;
    }

    if (domain == AF_INET) {
        if (stype != SOCK_STREAM && stype != SOCK_DGRAM) return -EPROTONOSUPPORT;
        net_sock_t *s = net_sock_alloc((int)stype);
        if (!s) return -ENOMEM;
        if (type & O_NONBLOCK) s->nonblock = 1;
        int fd = netsock_fd_alloc(s);
        if (fd < 0) { net_sock_free(s); return fd; }
        return (int64_t)fd;
    }

    return -EAFNOSUPPORT;
}

// ── 49: bind ─────────────────────────────────────────────────────────────
static int64_t sys_bind(uint64_t fd_n, uint64_t addr_va, uint64_t addrlen,
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    (void)addrlen;
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    if (fe->type == FD_NETSOCK && fe->inet) {
        const sockaddr_in_t *sin = (const sockaddr_in_t *)addr_va;
        if (sin->sin_family != AF_INET) return -EINVAL;
        net_sock_t *s = fe->inet;
        s->bind_ip   = sin->sin_addr;
        s->bind_port = (uint16_t)((sin->sin_port >> 8) | (sin->sin_port << 8));
        return 0;
    }

    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;
    const sockaddr_un_t *sa = (const sockaddr_un_t *)addr_va;
    if (sa->sun_family != AF_UNIX) return -EINVAL;

    unix_sock_t *s = fe->socket;
    if (s->state != SOCK_ST_UNBOUND) return -EINVAL;

    int i = 0;
    while (i < UNIX_PATH_MAX - 1 && sa->sun_path[i]) {
        s->path[i] = sa->sun_path[i]; i++;
    }
    s->path[i] = '\0';
    return 0;
}

// ── 50: listen ───────────────────────────────────────────────────────────
static int64_t sys_listen(uint64_t fd_n, uint64_t backlog __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        if (s->bind_port == 0) return -EINVAL;
        s->pcb = tcp_listen(s->bind_port);
        if (!s->pcb) return -ENOMEM;
        return 0;
    }

    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;
    unix_sock_t *s = fe->socket;
    if (s->path[0] == '\0') return -EINVAL;
    s->state = SOCK_ST_LISTENING;
    return 0;
}

// ── 42: connect ──────────────────────────────────────────────────────────
static int64_t sys_connect(uint64_t fd_n, uint64_t addr_va,
                           uint64_t addrlen __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    /* ── AF_INET TCP connect ── */
    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        /* Already connected? */
        if (s->pcb && tcp_established(s->pcb)) return -EISCONN;

        const sockaddr_in_t *sin = (const sockaddr_in_t *)addr_va;
        if (sin->sin_family != AF_INET) return -EINVAL;

        ip4_t  dst_ip   = sin->sin_addr;
        uint16_t dst_port = (uint16_t)((sin->sin_port >> 8) | (sin->sin_port << 8));

        s->pcb = tcp_connect(dst_ip, dst_port);
        if (!s->pcb) return -ECONNREFUSED;

        if (s->nonblock) return -EINPROGRESS;

        /* Block until ESTABLISHED (or timeout ~10s) */
        uint64_t deadline = tick_count + 1000;
        while (!tcp_established(s->pcb)) {
            if (tick_count >= deadline) {
                tcp_close(s->pcb);
                s->pcb = (void*)0;
                return -ETIMEDOUT;
            }
            net_tick();
            sched_yield();
        }
        return 0;
    }

    /* ── AF_UNIX connect ── */
    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;

    const sockaddr_un_t *sa = (const sockaddr_un_t *)addr_va;
    if (sa->sun_family != AF_UNIX) return -EINVAL;

    unix_sock_t *client = fe->socket;
    if (client->state != SOCK_ST_UNBOUND) return -EINVAL;

    unix_sock_t *server = unix_sock_find(sa->sun_path);
    if (!server) return -ENOENT;

    int next = (server->aq_tail + 1) % UNIX_ACCEPT_Q;
    if (next == server->aq_head) return -EBUSY;
    server->accept_q[server->aq_tail] = client;
    server->aq_tail = next;

    client->state = SOCK_ST_CONNECTING;

    uint64_t deadline = tick_count + 500;
    while (client->state == SOCK_ST_CONNECTING) {
        sched_yield();
        if (tick_count >= deadline) return -EBUSY;
    }
    return 0;
}

// ── 43: accept ───────────────────────────────────────────────────────────
static int64_t sys_accept(uint64_t fd_n,
                          uint64_t addr_va __attribute__((unused)),
                          uint64_t addrlen __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    /* ── AF_INET TCP accept ── */
    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *ls = fe->inet;
        if (!ls->pcb) return -EINVAL;

        /* Poll for incoming connection */
        struct tcp_pcb *cpcb = tcp_accept(ls->pcb);
        if (!cpcb) return -EAGAIN;

        net_sock_t *cs = net_sock_alloc(SOCK_STREAM);
        if (!cs) return -ENOMEM;
        cs->pcb = cpcb;

        int new_fd = netsock_fd_alloc(cs);
        if (new_fd < 0) { net_sock_free(cs); return -ENOMEM; }
        return (int64_t)new_fd;
    }

    /* ── AF_UNIX accept ── */
    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;

    unix_sock_t *server = fe->socket;
    if (server->state != SOCK_ST_LISTENING) return -EINVAL;

    if (server->aq_head == server->aq_tail) return -EAGAIN;

    unix_sock_t *client = server->accept_q[server->aq_head];
    server->aq_head = (server->aq_head + 1) % UNIX_ACCEPT_Q;

    unix_sock_t *peer = unix_sock_alloc();
    if (!peer) return -ENOMEM;

    peer->state   = SOCK_ST_CONNECTED;
    peer->peer    = client;
    client->peer  = peer;
    client->state = SOCK_ST_CONNECTED;

    int new_fd = sock_fd_alloc(peer);
    if (new_fd < 0) { unix_sock_free(peer); return -ENOMEM; }
    return (int64_t)new_fd;
}

/* 288: accept4 — same as accept, ignoring flags */
static int64_t sys_accept4(uint64_t fd_n, uint64_t addr_va, uint64_t addrlen,
                           uint64_t flags __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    return sys_accept(fd_n, addr_va, addrlen, 0, 0, 0);
}

// ── 44: sendto (also covers send) ────────────────────────────────────────
static int64_t sys_sendto(uint64_t fd_n, uint64_t buf_va, uint64_t len,
                          uint64_t flags __attribute__((unused)),
                          uint64_t dest_addr __attribute__((unused)),
                          uint64_t addrlen __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        if (!s->pcb || !tcp_established(s->pcb)) return -ENOTCONN;
        int n = tcp_write(s->pcb, (const uint8_t *)buf_va, (uint32_t)len);
        return n >= 0 ? (int64_t)n : -EAGAIN;
    }

    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;
    unix_sock_t *s = fe->socket;
    if (s->state != SOCK_ST_CONNECTED || !s->peer) return -EBADF;

    int written = unix_rx_push(s->peer, (const uint8_t *)buf_va, (uint32_t)len);
    return written > 0 ? (int64_t)written : -EAGAIN;
}

// ── 45: recvfrom (also covers recv) ──────────────────────────────────────
static int64_t sys_recvfrom(uint64_t fd_n, uint64_t buf_va, uint64_t len,
                            uint64_t flags __attribute__((unused)),
                            uint64_t src_addr __attribute__((unused)),
                            uint64_t addrlen __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        if (!s->pcb) return -ENOTCONN;
        net_tick();  /* pump incoming packets */
        int n = tcp_read(s->pcb, (uint8_t *)buf_va, (uint32_t)len);
        return n > 0 ? (int64_t)n : -EAGAIN;
    }

    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;
    unix_sock_t *s = fe->socket;
    if (s->state != SOCK_ST_CONNECTED) return -EBADF;

    int n = unix_rx_pop(s, (uint8_t *)buf_va, (uint32_t)len);
    return n > 0 ? (int64_t)n : -EAGAIN;
}

// ── 48: shutdown ─────────────────────────────────────────────────────────
static int64_t sys_shutdown(uint64_t fd_n,
                            uint64_t how __attribute__((unused)),
                            uint64_t a3 __attribute__((unused)),
                            uint64_t a4 __attribute__((unused)),
                            uint64_t a5 __attribute__((unused)),
                            uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;

    if (fe->type == FD_NETSOCK && fe->inet) {
        net_sock_t *s = fe->inet;
        if (s->pcb) tcp_close(s->pcb);
        s->pcb = (void*)0;
        return 0;
    }

    if (fe->type != FD_SOCK || !fe->socket) return -EBADF;
    unix_sock_t *s = fe->socket;
    if (s->peer) s->peer->state = SOCK_ST_UNBOUND;
    unix_sock_free(s);
    fe->socket = (void*)0;
    fd_free(current_fdt(), (int)fd_n);
    return 0;
}

// ── 400: shm_create (OcarinaOs custom) ────────────────────────────────────────
// shm_create(name, size) → fd
// Allocates a named shared memory object in /dev/shm/ backed by contiguous
// physical pages.  The caller (compositor) mmaps the returned fd MAP_SHARED.
// Clients open("/dev/shm/<name>") + mmap MAP_SHARED to get the same pages.
static int64_t sys_shm_create(uint64_t name_va, uint64_t size,
                              uint64_t a3 __attribute__((unused)),
                              uint64_t a4 __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) {
    const char *name = (const char *)name_va;
    if (!name || size == 0) return -EINVAL;

    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;

    vnode_t *vn = devfs_shm_create(name, size);
    if (!vn) return -ENOMEM;

    int fd = fd_alloc(fdt, FD_VFS, 0);
    if (fd < 0) return -ENOMEM;
    fd_entry_t *fe = fd_get(fdt, fd);
    fe->vnode  = vn;
    fe->offset = 0;
    return (int64_t)fd;
}

// ── Exec table (for sys_execve) ───────────────────────────────────────────────
#define EXEC_TABLE_MAX 8
typedef struct { char name[64]; const void *data; uint64_t size; } exec_entry_t;
static exec_entry_t g_exec_table[EXEC_TABLE_MAX];
static int          g_exec_count = 0;

void exec_register(const char *name, const void *data, uint64_t size) {
    if (g_exec_count >= EXEC_TABLE_MAX) return;
    exec_entry_t *e = &g_exec_table[g_exec_count++];
    int i = 0;
    while (name[i] && i < 63) { e->name[i] = name[i]; i++; }
    e->name[i] = '\0';
    e->data = data;
    e->size = size;
}

static const exec_entry_t *exec_find(const char *path) {
    /* Match by basename or full path */
    for (int i = 0; i < g_exec_count; i++) {
        const char *n = g_exec_table[i].name;
        /* exact match */
        int eq = 1;
        for (int j = 0; ; j++) {
            if (n[j] != path[j]) { eq = 0; break; }
            if (!n[j]) break;
        }
        if (eq) return &g_exec_table[i];
        /* basename match: find last '/' in path */
        const char *base = path;
        for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
        eq = 1;
        for (int j = 0; ; j++) {
            if (n[j] != base[j]) { eq = 0; break; }
            if (!n[j]) break;
        }
        if (eq) return &g_exec_table[i];
    }
    return (void*)0;
}

// ── Fork child trampoline ─────────────────────────────────────────────────────
extern void linux_fork_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);
extern void vmm_switch_pagemap(pagemap_t *pm);

static void linux_fork_child_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;
    vmm_switch_pagemap(proc->pagemap);
    uint64_t rip    = t->user_rip;
    uint64_t rsp    = t->user_rsp;
    uint64_t rflags = t->user_rflags ? t->user_rflags : 0x202ULL;
    t->user_rip    = 0;
    t->user_rsp    = 0;
    t->user_rflags = 0;
    linux_fork_enter_userspace(rip, rsp, rflags);
}

// ── Exec child trampoline ─────────────────────────────────────────────────────
// Identical to linux_userspace_trampoline in main.c but defined here so
// sys_execve can use it without touching main.c.
extern void linux_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);

static void linux_exec_child_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;
    vmm_switch_pagemap(proc->pagemap);
    uint64_t rip = t->user_rip;
    uint64_t rsp = t->user_rsp;
    t->user_rip  = 0;
    t->user_rsp  = 0;
    linux_enter_userspace(rip, rsp, 0x202ULL);
}

// ── User stack constants (must match main.c) ──────────────────────────────────
#define FORK_STACK_PAGES 8ULL
#define FORK_STACK_TOP   0x00007FFFFFFFF000ULL
#define FORK_STACK_BASE  (FORK_STACK_TOP - FORK_STACK_PAGES * 4096ULL)

// ── 22: pipe ──────────────────────────────────────────────────────────────────
// pipe(int pipefd[2]) – pipefd[0]=read end, pipefd[1]=write end
static int64_t sys_pipe(uint64_t pipefd_va,
                        uint64_t a2 __attribute__((unused)),
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    int *pipefd = (int *)pipefd_va;
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;

    pipe_t *p = pipe_alloc();
    if (!p) return -ENOMEM;

    /* Read end (fd[0]) */
    int rfd = fd_alloc(fdt, FD_PIPE, 0);
    if (rfd < 0) { pipe_close_read(p); pipe_close_write(p); return -ENOMEM; }
    fd_entry_t *rfe = fd_get(fdt, rfd);
    rfe->pipe       = p;
    rfe->pipe_write = 0;

    /* Write end (fd[1]) */
    int wfd = fd_alloc(fdt, FD_PIPE, 0);
    if (wfd < 0) {
        fd_free(fdt, rfd);
        pipe_close_read(p); pipe_close_write(p);
        return -ENOMEM;
    }
    fd_entry_t *wfe = fd_get(fdt, wfd);
    wfe->pipe       = p;
    wfe->pipe_write = 1;

    pipefd[0] = rfd;
    pipefd[1] = wfd;
    return 0;
}

// ── 33: dup2 ──────────────────────────────────────────────────────────────────
static int64_t sys_dup2(uint64_t oldfd_n, uint64_t newfd_n,
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;
    int oldfd = (int)oldfd_n, newfd = (int)newfd_n;
    if (oldfd < 0 || oldfd >= FD_MAX || newfd < 0 || newfd >= FD_MAX) return -EBADF;
    fd_entry_t *src = fd_get(fdt, oldfd);
    if (!src) return -EBADF;
    if (oldfd == newfd) return (int64_t)newfd;
    /* Close existing newfd if open */
    fd_entry_t *dst = fd_get(fdt, newfd);
    if (dst) {
        if (dst->type == FD_VFS  && dst->vnode)  vfs_close(dst->vnode);
        if (dst->type == FD_SOCK && dst->socket)  unix_sock_free((unix_sock_t *)dst->socket);
        if (dst->type == FD_PIPE && dst->pipe) {
            if (dst->pipe_write) pipe_close_write((pipe_t *)dst->pipe);
            else                 pipe_close_read ((pipe_t *)dst->pipe);
        }
    }
    fdt->entries[newfd] = fdt->entries[oldfd];
    return (int64_t)newfd;
}

// ── 57: fork ──────────────────────────────────────────────────────────────────
static int64_t sys_fork(uint64_t a1 __attribute__((unused)),
                        uint64_t a2 __attribute__((unused)),
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    process_t *parent = current_proc();
    if (!parent) return -ENOMEM;

    process_t *child = process_fork(parent);
    if (!child) return -ENOMEM;

    thread_t *ct = thread_create(child, linux_fork_child_trampoline);
    if (!ct) return -ENOMEM;

    /* The child returns to the same instruction after the SYSCALL.
     * per_cpu_data.user_rip = RCX = return address saved by SYSCALL.
     * per_cpu_data.user_rsp = the user stack pointer at SYSCALL entry.
     * per_cpu_data.user_rflags = R11 (RFLAGS) saved by SYSCALL. */
    ct->user_rip    = per_cpu_data.user_rip;
    ct->user_rsp    = per_cpu_data.user_rsp;
    ct->user_rflags = per_cpu_data.user_rflags;

    sched_add_thread(ct);
    return (int64_t)child->pid;   /* parent sees child pid */
}

// ── 59: execve ────────────────────────────────────────────────────────────────
static int64_t sys_execve(uint64_t path_va,
                          uint64_t argv_va __attribute__((unused)),
                          uint64_t envp_va __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    const char *path = (const char *)path_va;
    const exec_entry_t *e = exec_find(path);
    if (!e) return -ENOENT;

    /* Create a fresh process + pagemap for the new image */
    process_t *new_proc = process_create(PERSONALITY_LINUX);
    if (!new_proc) return -ENOMEM;

    elf_load_result_t res;
    if (elf_load(e->data, (size_t)e->size, new_proc->pagemap, &res) != 0) {
        return -ENOENT;
    }

    /* Map a user stack */
    for (uint64_t i = 0; i < FORK_STACK_PAGES; i++) {
        void *phys = pmm_alloc();
        if (!phys) return -ENOMEM;
        uint64_t virt = FORK_STACK_BASE + i * 4096ULL;
        vmm_map_page(new_proc->pagemap, virt, (uint64_t)phys,
                     VMM_USER | VMM_WRITABLE | VMM_NX);
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }

    process_t *parent = current_proc();

    new_proc->pdata.linux.uid         = parent ? parent->pdata.linux.uid : 1000;
    new_proc->pdata.linux.gid         = parent ? parent->pdata.linux.gid : 1000;
    new_proc->pdata.linux.brk_start   = res.brk_start;
    new_proc->pdata.linux.brk_current = res.brk_start;
    new_proc->pdata.linux.mmap_next   = 0x7F0000000000ULL;
    new_proc->pdata.linux.fdt         = fd_table_create();

    thread_t *nt = thread_create(new_proc, linux_exec_child_trampoline);
    if (!nt) return -ENOMEM;

    nt->user_rip = res.entry;
    nt->user_rsp = FORK_STACK_TOP - 16ULL;

    sched_add_thread(nt);

    /* Exit the calling thread — execve does not return */
    thread_exit();
    __builtin_unreachable();
}

// ── 61: waitpid ───────────────────────────────────────────────────────────────
static int64_t sys_waitpid(uint64_t pid_n, uint64_t status_va,
                           uint64_t options __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    int target_pid = (int)(int64_t)pid_n;

    for (;;) {
        /* Scan the run queue for the target process */
        thread_t *head = sched_run_queue_head();
        thread_t *t    = head;
        process_t *found = (void*)0;
        if (t) {
            do {
                if (t->process && (int)(int64_t)t->process->pid == target_pid) {
                    found = t->process;
                    break;
                }
                t = t->next;
            } while (t && t != head);
        }

        if (!found) return -ECHILD;   /* no such child */

        if (found->zombie) {
            if (status_va) *(int *)status_va = found->exit_code << 8;
            return target_pid;
        }

        sched_yield();
    }
}

// ── 54: setsockopt / 55: getsockopt (stubs) ──────────────────────────────
static int64_t sys_setsockopt(uint64_t a1 __attribute__((unused)),
                              uint64_t a2 __attribute__((unused)),
                              uint64_t a3 __attribute__((unused)),
                              uint64_t a4 __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) { return 0; }
static int64_t sys_getsockopt(uint64_t a1 __attribute__((unused)),
                              uint64_t a2 __attribute__((unused)),
                              uint64_t a3 __attribute__((unused)),
                              uint64_t a4 __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) { return 0; }

// ── 51: getsockname ───────────────────────────────────────────────────────
static int64_t sys_getsockname(uint64_t fd_n, uint64_t addr_va, uint64_t len_va,
                               uint64_t a4 __attribute__((unused)),
                               uint64_t a5 __attribute__((unused)),
                               uint64_t a6 __attribute__((unused))) {
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe || fe->type != FD_NETSOCK || !fe->inet) return -EBADF;
    if (!addr_va || !len_va) return 0;
    sockaddr_in_t *sa = (sockaddr_in_t *)addr_va;
    uint32_t *plen = (uint32_t *)len_va;
    sa->sin_family = AF_INET;
    sa->sin_port   = fe->inet->bind_port;
    sa->sin_addr   = g_my_ip;
    *plen = (uint32_t)sizeof(sockaddr_in_t);
    return 0;
}

// ── 52: getpeername ───────────────────────────────────────────────────────
static int64_t sys_getpeername(uint64_t fd_n __attribute__((unused)),
                               uint64_t a2 __attribute__((unused)),
                               uint64_t a3 __attribute__((unused)),
                               uint64_t a4 __attribute__((unused)),
                               uint64_t a5 __attribute__((unused)),
                               uint64_t a6 __attribute__((unused))) { return -ENOTCONN; }

// ── 202: futex (stub — cooperative scheduler, no real contention) ─────────
#define FUTEX_WAIT       0
#define FUTEX_WAKE       1
#define FUTEX_WAIT_BITSET 9
static int64_t sys_futex(uint64_t uaddr, uint64_t op, uint64_t val,
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    uint32_t fop = (uint32_t)(op & 0x7F);
    if (fop == FUTEX_WAIT || fop == FUTEX_WAIT_BITSET) {
        volatile uint32_t *p = (volatile uint32_t *)uaddr;
        if (*p != (uint32_t)val) return -EAGAIN;
        sched_yield();
        return 0;
    }
    if (fop == FUTEX_WAKE) {
        return 1;   /* pretend we woke 1 waiter */
    }
    return 0;
}

// ── 273: set_robust_list / 274: get_robust_list (stubs) ──────────────────
static int64_t sys_set_robust_list(uint64_t a1 __attribute__((unused)),
                                   uint64_t a2 __attribute__((unused)),
                                   uint64_t a3 __attribute__((unused)),
                                   uint64_t a4 __attribute__((unused)),
                                   uint64_t a5 __attribute__((unused)),
                                   uint64_t a6 __attribute__((unused))) { return 0; }

// ── 232: epoll_wait / 233: epoll_ctl / 291: epoll_create1 (stubs) ────────
static int64_t sys_epoll_create1(uint64_t a1 __attribute__((unused)),
                                 uint64_t a2 __attribute__((unused)),
                                 uint64_t a3 __attribute__((unused)),
                                 uint64_t a4 __attribute__((unused)),
                                 uint64_t a5 __attribute__((unused)),
                                 uint64_t a6 __attribute__((unused))) {
    /* Return a dummy fd — epoll not yet implemented, programs use poll fallback */
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -ENOMEM;
    int fd = fd_alloc(fdt, FD_STDIN, 0);  /* placeholder type */
    return fd >= 0 ? (int64_t)fd : -ENOMEM;
}
static int64_t sys_epoll_ctl(uint64_t a1 __attribute__((unused)),
                             uint64_t a2 __attribute__((unused)),
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) { return 0; }
static int64_t sys_epoll_wait(uint64_t a1 __attribute__((unused)),
                              uint64_t a2 __attribute__((unused)),
                              uint64_t a3 __attribute__((unused)),
                              uint64_t a4 __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) {
    sched_yield();
    return 0;   /* no events — caller will retry */
}

// ── 290: eventfd2 (stub) ─────────────────────────────────────────────────
static int64_t sys_eventfd2(uint64_t a1 __attribute__((unused)),
                             uint64_t a2 __attribute__((unused)),
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -ENOMEM;
    int fd = fd_alloc(fdt, FD_STDIN, 0);
    return fd >= 0 ? (int64_t)fd : -ENOMEM;
}

// ── 4/5: stat / fstat (minimal stubs) ────────────────────────────────────
typedef struct {
    uint64_t st_dev; uint64_t st_ino; uint64_t st_nlink;
    uint32_t st_mode; uint32_t st_uid; uint32_t st_gid; uint32_t _pad;
    uint64_t st_rdev; int64_t st_size;
    int64_t st_blksize; int64_t st_blocks;
    int64_t st_atime_sec; uint64_t st_atime_nsec;
    int64_t st_mtime_sec; uint64_t st_mtime_nsec;
    int64_t st_ctime_sec; uint64_t st_ctime_nsec;
} kstat_t;

static int64_t sys_fstat(uint64_t fd_n, uint64_t statbuf,
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    if (!statbuf) return -EFAULT;
    fd_entry_t *fe = fd_get(current_fdt(), (int)fd_n);
    if (!fe) return -EBADF;
    kstat_t *st = (kstat_t *)statbuf;
    for (int i = 0; i < (int)sizeof(kstat_t); i++) ((uint8_t*)st)[i] = 0;
    st->st_blksize = 4096;
    if (fe->type == FD_SERIAL || fe->type == FD_STDIN) {
        st->st_mode = 0x2180;   /* S_IFCHR | 0600 */
        st->st_rdev = 0x0501;   /* tty device */
    } else if (fe->type == FD_VFS && fe->vnode) {
        if (fe->vnode->type == VFS_TYPE_DIR) {
            st->st_mode = 0x41ED;   /* S_IFDIR | 0755 */
        } else {
            st->st_mode  = 0x81A4;  /* S_IFREG | 0644 */
            st->st_size  = (int64_t)fe->vnode->size;
            st->st_blocks = (int64_t)((fe->vnode->size + 511) / 512);
        }
    } else if (fe->type == FD_PIPE) {
        st->st_mode = 0x1180;   /* S_IFIFO | 0600 */
    } else {
        st->st_mode = 0x2180;
    }
    return 0;
}
static int64_t sys_stat(uint64_t path_va, uint64_t statbuf,
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    if (!statbuf) return -EFAULT;
    kstat_t *st = (kstat_t *)statbuf;
    for (int i = 0; i < (int)sizeof(kstat_t); i++) ((uint8_t*)st)[i] = 0;
    st->st_blksize = 4096;
    /* Try to find the vnode and return its size */
    if (path_va) {
        vnode_t *vn = NULL;
        if (vfs_lookup((const char *)path_va, &vn) == 0 && vn) {
            if (vn->type == VFS_TYPE_DIR) {
                st->st_mode = 0x41ED;
            } else {
                st->st_mode  = 0x81A4;
                st->st_size  = (int64_t)vn->size;
                st->st_blocks = (int64_t)((vn->size + 511) / 512);
            }
            return 0;
        }
        return -ENOENT;
    }
    st->st_mode = 0x81A4;
    return 0;
}

// ── 21: access ────────────────────────────────────────────────────────────────
static int64_t sys_access(uint64_t path_va, uint64_t mode __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    if (!path_va) return -EFAULT;
    vnode_t *vn = NULL;
    int r = vfs_lookup((const char *)path_va, &vn);
    return (r == 0) ? 0 : -ENOENT;
}

// ── 157: prctl (stub) ─────────────────────────────────────────────────────
static int64_t sys_prctl(uint64_t a1 __attribute__((unused)),
                         uint64_t a2 __attribute__((unused)),
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) { return 0; }

// ── 302: prlimit64 (stub) ────────────────────────────────────────────────
static int64_t sys_prlimit64(uint64_t a1 __attribute__((unused)),
                             uint64_t a2 __attribute__((unused)),
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) { return 0; }

// ── 89: readlink ──────────────────────────────────────────────────────────────
static int64_t sys_readlink(uint64_t path_va, uint64_t buf_va, uint64_t bufsz,
                            uint64_t a4 __attribute__((unused)),
                            uint64_t a5 __attribute__((unused)),
                            uint64_t a6 __attribute__((unused))) {
    if (!path_va || !buf_va || !bufsz) return -EINVAL;
    const char *path = (const char *)path_va;
    char       *buf  = (char *)buf_va;
    const char *target = NULL;
    /* Handle common /proc symlinks */
    if (path[0]=='/'&&path[1]=='p'&&path[2]=='r'&&path[3]=='o'&&path[4]=='c') {
        if (path[5]=='/'&&path[6]=='s'&&path[7]=='e'&&path[8]=='l'&&path[9]=='f') {
            if (path[10]=='/'&&path[11]=='e'&&path[12]=='x'&&path[13]=='e')
                target = "/userspace/hello";
            else if (path[10]=='/'&&path[11]=='f'&&path[12]=='d')
                return -ENOENT;
        }
    }
    if (!target) return -ENOENT;
    size_t i = 0;
    while (target[i] && i < bufsz) { buf[i] = target[i]; i++; }
    return (int64_t)i;
}

// ── 217: getdents64 (stub) ───────────────────────────────────────────────
static int64_t sys_getdents64(uint64_t a1 __attribute__((unused)),
                              uint64_t a2 __attribute__((unused)),
                              uint64_t a3 __attribute__((unused)),
                              uint64_t a4 __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) { return 0; }

// ── 46/47: sendmsg/recvmsg — iovec wrapper around sendto/recvfrom ─────────
typedef struct { uint64_t msg_name; uint32_t msg_namelen; uint32_t _pad;
                 uint64_t msg_iov;  uint64_t msg_iovlen;
                 uint64_t msg_control; uint64_t msg_controllen;
                 int32_t  msg_flags; } msghdr_t;

/* SCM_RIGHTS cmsg handling */
#define SOL_SOCKET  1
#define SCM_RIGHTS  1

typedef struct {
    uint64_t cmsg_len;
    int      cmsg_level;
    int      cmsg_type;
    /* followed by data */
} cmsghdr_t;

/* Resolve a process fd to its kernel-virtual shared memory pointer. */
static int resolve_fd_to_shm(int fdn, uint8_t **kvirt_out, uint64_t *size_out) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return 0;
    fd_entry_t *fe = fd_get(fdt, fdn);
    if (!fe) return 0;
    /* VFS-backed shm node */
    if (fe->type == FD_VFS && fe->vnode && fe->vnode->ops && fe->vnode->ops->mmap_phys) {
        uint64_t phys_size = 0;
        uint64_t phys = fe->vnode->ops->mmap_phys(fe->vnode, 0, &phys_size);
        if (!phys) return 0;
        *kvirt_out = (uint8_t *)phys_to_virt(phys);
        *size_out  = phys_size;
        return 1;
    }
    /* NETSOCK/STDIN: not mappable */
    return 0;
}

static int64_t sys_sendmsg(uint64_t fd_n, uint64_t mhdr_va,
                           uint64_t flags __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    const msghdr_t *mh = (const msghdr_t *)mhdr_va;

    /* ── Handle SCM_RIGHTS ancillary data ── */
    fd_entry_t *send_fe = fd_get(current_fdt(), (int)fd_n);
    if (send_fe && (send_fe->type == FD_SOCK || send_fe->type == FD_NETSOCK) &&
        mh->msg_control && mh->msg_controllen >= sizeof(cmsghdr_t)) {
        const cmsghdr_t *cm = (const cmsghdr_t *)mh->msg_control;
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            const int *fds = (const int *)((const uint8_t *)cm + sizeof(cmsghdr_t));
            int nfds = (int)((cm->cmsg_len - sizeof(cmsghdr_t)) / sizeof(int));
            unix_sock_t *peer_sock = (void*)0;
            if (send_fe->type == FD_SOCK && send_fe->socket) {
                unix_sock_t *s = send_fe->socket;
                if (s->peer) peer_sock = s->peer;
            }
            if (peer_sock) {
                for (int i = 0; i < nfds && i < 8; i++) {
                    uint8_t *kv = (void*)0; uint64_t sz = 0;
                    if (resolve_fd_to_shm(fds[i], &kv, &sz))
                        unix_fd_push(peer_sock, kv, sz);
                }
            }
        }
    }

    /* ── Send iov data ── */
    const iovec_t *iov = (const iovec_t *)mh->msg_iov;
    int64_t total = 0;
    for (uint64_t i = 0; i < mh->msg_iovlen; i++) {
        int64_t n = sys_sendto(fd_n, iov[i].iov_base, iov[i].iov_len, 0, 0, 0);
        if (n < 0) return total > 0 ? total : n;
        total += n;
    }
    return total;
}

static int64_t sys_recvmsg(uint64_t fd_n, uint64_t mhdr_va,
                           uint64_t flags __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    msghdr_t *mh = (msghdr_t *)mhdr_va;
    iovec_t  *iov = (iovec_t *)mh->msg_iov;
    int64_t total = 0;
    for (uint64_t i = 0; i < mh->msg_iovlen; i++) {
        int64_t n = sys_recvfrom(fd_n, iov[i].iov_base, iov[i].iov_len, 0, 0, 0);
        if (n < 0) return total > 0 ? total : n;
        total += n;
    }
    return total;
}

// ── 56: clone (minimal — treat as fork for CLONE_VM|CLONE_THREAD) ─────────
#define CLONE_VM     0x100
#define CLONE_THREAD 0x10000
static int64_t sys_clone(uint64_t flags, uint64_t child_stack,
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    /* For CLONE_VM|CLONE_THREAD: create a new thread in the same process */
    process_t *proc = current_proc();
    if (!proc) return -ENOMEM;
    thread_t *nt = thread_create(proc, linux_fork_child_trampoline);
    if (!nt) return -ENOMEM;
    nt->user_rip    = per_cpu_data.user_rip;
    nt->user_rsp    = child_stack ? child_stack : per_cpu_data.user_rsp;
    nt->user_rflags = per_cpu_data.user_rflags ? per_cpu_data.user_rflags : 0x202ULL;
    sched_add_thread(nt);
    (void)flags;
    return (int64_t)nt->tid;
}

// ── 319: memfd_create — anonymous shared memory file ─────────────────────────
// Creates an unnamed memory-backed FD (similar to /dev/shm but anonymous).
// Used by Wayland clients to share pixel buffers with the compositor.
static int64_t sys_memfd_create(uint64_t name_va __attribute__((unused)),
                                uint64_t flags   __attribute__((unused)),
                                uint64_t a3 __attribute__((unused)),
                                uint64_t a4 __attribute__((unused)),
                                uint64_t a5 __attribute__((unused)),
                                uint64_t a6 __attribute__((unused))) {
    static int memfd_serial = 0;
    /* Build a unique name like "memfd:0" */
    char name[32] = "memfd:";
    int n = memfd_serial++;
    int i = 6;
    if (n == 0) { name[i++] = '0'; }
    else {
        char tmp[16]; int ti = 0;
        while (n > 0) { tmp[ti++] = (char)('0' + n % 10); n /= 10; }
        while (ti-- > 0) name[i++] = tmp[ti];
    }
    name[i] = '\0';

    /* Allocate one page as initial backing (client will ftruncate to resize) */
    void *phys = pmm_alloc();
    if (!phys) return -ENOMEM;
    /* Zero the page */
    uint64_t *kp = phys_to_virt((uint64_t)phys);
    for (int j = 0; j < 512; j++) kp[j] = 0;

    vnode_t *vn = devfs_shm_create(name, (uint64_t)4096);
    if (!vn) return -ENOMEM;

    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;
    int fd = fd_alloc(fdt, FD_VFS, 0);
    if (fd < 0) return -ENOMEM;
    fd_entry_t *fe = fd_get(fdt, fd);
    fe->vnode  = vn;
    fe->offset = 0;
    return (int64_t)fd;
}

// ── 77: ftruncate — resize an fd (used for memfd before mmap) ────────────────
static int64_t sys_ftruncate(uint64_t fd_n, uint64_t length,
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) {
    (void)fd_n; (void)length;
    /* Stub: our devfs_shm already has enough pages for the mmap */
    return 0;
}

// ── 32: dup ───────────────────────────────────────────────────────────────────
static int64_t sys_dup(uint64_t oldfd_n,
                       uint64_t a2 __attribute__((unused)),
                       uint64_t a3 __attribute__((unused)),
                       uint64_t a4 __attribute__((unused)),
                       uint64_t a5 __attribute__((unused)),
                       uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -EBADF;
    fd_entry_t *src = fd_get(fdt, (int)oldfd_n);
    if (!src) return -EBADF;
    /* Find lowest free fd starting at 0 */
    for (int i = 0; i < FD_MAX; i++) {
        if (!fd_get(fdt, i)) {
            fdt->entries[i] = fdt->entries[(int)oldfd_n];
            return (int64_t)i;
        }
    }
    return -ENOMEM;
}

// ── 292: dup3 ─────────────────────────────────────────────────────────────────
static int64_t sys_dup3(uint64_t oldfd_n, uint64_t newfd_n,
                        uint64_t flags __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) {
    return sys_dup2(oldfd_n, newfd_n, 0, 0, 0, 0);
}

// ── 293: pipe2 ────────────────────────────────────────────────────────────────
static int64_t sys_pipe2(uint64_t pipefd_va, uint64_t flags __attribute__((unused)),
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) {
    return sys_pipe(pipefd_va, 0, 0, 0, 0, 0);
}

// ── 53: socketpair ────────────────────────────────────────────────────────────
static int64_t sys_socketpair(uint64_t domain, uint64_t type __attribute__((unused)),
                               uint64_t proto __attribute__((unused)),
                               uint64_t sv_va,
                               uint64_t a5 __attribute__((unused)),
                               uint64_t a6 __attribute__((unused))) {
    if (domain != (uint64_t)AF_UNIX) return -EAFNOSUPPORT;
    int *sv = (int *)sv_va;
    unix_sock_t *s1 = unix_sock_alloc();
    unix_sock_t *s2 = unix_sock_alloc();
    if (!s1 || !s2) {
        if (s1) unix_sock_free(s1);
        if (s2) unix_sock_free(s2);
        return -ENOMEM;
    }
    s1->state = SOCK_ST_CONNECTED; s1->peer = s2;
    s2->state = SOCK_ST_CONNECTED; s2->peer = s1;
    int fd1 = sock_fd_alloc(s1);
    int fd2 = sock_fd_alloc(s2);
    if (fd1 < 0 || fd2 < 0) return -ENOMEM;
    sv[0] = fd1; sv[1] = fd2;
    return 0;
}

// ── 62: kill (stub) ──────────────────────────────────────────────────────────
static int64_t sys_kill(uint64_t a1 __attribute__((unused)),
                        uint64_t a2 __attribute__((unused)),
                        uint64_t a3 __attribute__((unused)),
                        uint64_t a4 __attribute__((unused)),
                        uint64_t a5 __attribute__((unused)),
                        uint64_t a6 __attribute__((unused))) { return 0; }

// ── 15: rt_sigreturn (stub) ──────────────────────────────────────────────────
static int64_t sys_rt_sigreturn(uint64_t a1 __attribute__((unused)),
                                uint64_t a2 __attribute__((unused)),
                                uint64_t a3 __attribute__((unused)),
                                uint64_t a4 __attribute__((unused)),
                                uint64_t a5 __attribute__((unused)),
                                uint64_t a6 __attribute__((unused))) { return 0; }

// ── 234: tgkill (stub) ───────────────────────────────────────────────────────
static int64_t sys_tgkill(uint64_t a1 __attribute__((unused)),
                          uint64_t a2 __attribute__((unused)),
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) { return 0; }

// ── 79: getcwd ────────────────────────────────────────────────────────────────
static int64_t sys_getcwd(uint64_t buf_va, uint64_t size,
                          uint64_t a3 __attribute__((unused)),
                          uint64_t a4 __attribute__((unused)),
                          uint64_t a5 __attribute__((unused)),
                          uint64_t a6 __attribute__((unused))) {
    if (!buf_va || size < 2) return -EINVAL;
    char *buf = (char *)buf_va;
    buf[0] = '/'; buf[1] = '\0';
    return (int64_t)buf_va;
}

// ── 99: sysinfo (stub) ────────────────────────────────────────────────────────
typedef struct {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram;
    uint64_t totalswap, freeswap;
    uint16_t procs;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
} sysinfo_t;

static int64_t sys_sysinfo(uint64_t info_va,
                           uint64_t a2 __attribute__((unused)),
                           uint64_t a3 __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    if (!info_va) return -EFAULT;
    sysinfo_t *si = (sysinfo_t *)info_va;
    uint8_t *p = (uint8_t *)si;
    for (int i = 0; i < (int)sizeof(sysinfo_t); i++) p[i] = 0;
    si->totalram = 256ULL * 1024 * 1024;   /* 256 MB */
    si->freeram  = 128ULL * 1024 * 1024;
    si->mem_unit = 1;
    si->procs    = 2;
    return 0;
}

// ── 97: getrlimit / 163: setrlimit / 302: prlimit64 ─────────────────────────
typedef struct { uint64_t rlim_cur; uint64_t rlim_max; } rlimit_t;
#define RLIM_INFINITY (~0ULL)
static int64_t sys_getrlimit(uint64_t resource __attribute__((unused)),
                             uint64_t rlim_va,
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) {
    if (rlim_va) {
        rlimit_t *r = (rlimit_t *)rlim_va;
        r->rlim_cur = RLIM_INFINITY;
        r->rlim_max = RLIM_INFINITY;
    }
    return 0;
}
static int64_t sys_setrlimit(uint64_t a1 __attribute__((unused)),
                             uint64_t a2 __attribute__((unused)),
                             uint64_t a3 __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) { return 0; }

// ── 230: clock_nanosleep (stub) ──────────────────────────────────────────────
static int64_t sys_clock_nanosleep(uint64_t a1 __attribute__((unused)),
                                   uint64_t a2 __attribute__((unused)),
                                   uint64_t a3 __attribute__((unused)),
                                   uint64_t a4 __attribute__((unused)),
                                   uint64_t a5 __attribute__((unused)),
                                   uint64_t a6 __attribute__((unused))) {
    sched_yield(); return 0;
}

// ── 318: getrandom ────────────────────────────────────────────────────────────
static int64_t sys_getrandom(uint64_t buf_va, uint64_t buflen,
                             uint64_t flags __attribute__((unused)),
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) {
    uint8_t *p = (uint8_t *)buf_va;
    /* Deterministic but non-zero pseudo-random bytes (no HW RNG yet) */
    for (uint64_t i = 0; i < buflen; i++) p[i] = (uint8_t)(0xAB ^ (i * 0x1D) ^ (i >> 8));
    return (int64_t)buflen;
}

// ── Inotify / timerfd / signalfd stubs ────────────────────────────────────────
static int64_t sys_inotify_init1(uint64_t a1 __attribute__((unused)),
                                 uint64_t a2 __attribute__((unused)),
                                 uint64_t a3 __attribute__((unused)),
                                 uint64_t a4 __attribute__((unused)),
                                 uint64_t a5 __attribute__((unused)),
                                 uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -ENOMEM;
    int fd = fd_alloc(fdt, FD_STDIN, 0);
    return fd >= 0 ? (int64_t)fd : -ENOMEM;
}
static int64_t sys_stub0(uint64_t a1 __attribute__((unused)),
                         uint64_t a2 __attribute__((unused)),
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) { return 0; }
static int64_t sys_stub_fd(uint64_t a1 __attribute__((unused)),
                           uint64_t a2 __attribute__((unused)),
                           uint64_t a3 __attribute__((unused)),
                           uint64_t a4 __attribute__((unused)),
                           uint64_t a5 __attribute__((unused)),
                           uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return -ENOMEM;
    int fd = fd_alloc(fdt, FD_STDIN, 0);
    return fd >= 0 ? (int64_t)fd : -ENOMEM;
}

// ── 269: faccessat ───────────────────────────────────────────────────────────
static int64_t sys_faccessat(uint64_t dirfd __attribute__((unused)),
                             uint64_t path_va, uint64_t mode,
                             uint64_t a4 __attribute__((unused)),
                             uint64_t a5 __attribute__((unused)),
                             uint64_t a6 __attribute__((unused))) {
    return sys_access(path_va, mode, 0, 0, 0, 0);
}

// ── 262: newfstatat ──────────────────────────────────────────────────────────
static int64_t sys_newfstatat(uint64_t dirfd __attribute__((unused)),
                              uint64_t path_va, uint64_t statbuf,
                              uint64_t flags __attribute__((unused)),
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) {
    return sys_stat(path_va, statbuf, 0, 0, 0, 0);
}

// ── 267: readlinkat ──────────────────────────────────────────────────────────
static int64_t sys_readlinkat(uint64_t dirfd __attribute__((unused)),
                              uint64_t path_va, uint64_t buf_va,
                              uint64_t bufsz,
                              uint64_t a5 __attribute__((unused)),
                              uint64_t a6 __attribute__((unused))) {
    return sys_readlink(path_va, buf_va, bufsz, 0, 0, 0);
}

// ── 332: statx (stub) ────────────────────────────────────────────────────────
static int64_t sys_statx(uint64_t dirfd __attribute__((unused)),
                         uint64_t path_va, uint64_t flags __attribute__((unused)),
                         uint64_t mask __attribute__((unused)),
                         uint64_t statxbuf,
                         uint64_t a6 __attribute__((unused))) {
    /* statx buf is 256 bytes; zero it and fill basics */
    if (!statxbuf) return -EFAULT;
    uint8_t *p = (uint8_t *)statxbuf;
    for (int i = 0; i < 256; i++) p[i] = 0;
    /* stx_mode at offset 0 */
    if (path_va) {
        vnode_t *vn = NULL;
        if (vfs_lookup((const char *)path_va, &vn) != 0) return -ENOENT;
        uint16_t mode = (vn->type == VFS_TYPE_DIR) ? 0x41ED : 0x81A4;
        *(uint16_t *)(p + 0) = mode;
        *(uint32_t *)(p + 24) = vn->size;  /* stx_size at offset ~24 */
    }
    return 0;
}

// ── 436: close_range (stub) ──────────────────────────────────────────────────
static int64_t sys_close_range(uint64_t first, uint64_t last,
                               uint64_t flags __attribute__((unused)),
                               uint64_t a4 __attribute__((unused)),
                               uint64_t a5 __attribute__((unused)),
                               uint64_t a6 __attribute__((unused))) {
    fd_table_t *fdt = current_fdt();
    if (!fdt) return 0;
    for (uint64_t i = first; i <= last && i < FD_MAX; i++) {
        fd_entry_t *fe = fd_get(fdt, (int)i);
        if (fe) {
            if (fe->type == FD_VFS  && fe->vnode)  vfs_close(fe->vnode);
            if (fe->type == FD_SOCK && fe->socket) unix_sock_free((unix_sock_t *)fe->socket);
            fd_free(fdt, (int)i);
        }
    }
    return 0;
}

// ── 80/258/91/93/280 misc file stubs ─────────────────────────────────────────
static int64_t sys_chdir(uint64_t a1 __attribute__((unused)),
                         uint64_t a2 __attribute__((unused)),
                         uint64_t a3 __attribute__((unused)),
                         uint64_t a4 __attribute__((unused)),
                         uint64_t a5 __attribute__((unused)),
                         uint64_t a6 __attribute__((unused))) { return 0; }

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

    /* poll (Phase M3) */
    table[7]   = sys_poll;

    /* AF_UNIX sockets (Phase M2b) */
    table[41]  = sys_socket;
    table[42]  = sys_connect;
    table[43]  = sys_accept;
    table[44]  = sys_sendto;
    table[45]  = sys_recvfrom;
    table[48]  = sys_shutdown;
    table[49]  = sys_bind;
    table[50]  = sys_listen;

    /* Custom OcarinaOs syscalls (Phase M3) */
    table[400] = sys_shm_create;

    /* Phase M5: fork/exec/pipe/dup2/waitpid */
    table[22]  = sys_pipe;
    table[33]  = sys_dup2;
    table[57]  = sys_fork;
    table[59]  = sys_execve;
    table[61]  = sys_waitpid;

    /* AF_INET TCP sockets + extended socket API */
    table[51]  = sys_getsockname;
    table[52]  = sys_getpeername;
    table[54]  = sys_setsockopt;
    table[55]  = sys_getsockopt;
    table[46]  = sys_sendmsg;
    table[47]  = sys_recvmsg;
    table[56]  = sys_clone;
    table[288] = sys_accept4;

    /* Threading + synchronization */
    table[202] = sys_futex;
    table[273] = sys_set_robust_list;
    table[274] = sys_set_robust_list;   /* get_robust_list */

    /* epoll */
    table[232] = sys_epoll_wait;
    table[233] = sys_epoll_ctl;
    table[291] = sys_epoll_create1;

    /* eventfd2 */
    table[290] = sys_eventfd2;

    /* stat family */
    table[4]   = sys_stat;
    table[5]   = sys_fstat;

    /* memfd + ftruncate */
    table[319] = sys_memfd_create;
    table[77]  = sys_ftruncate;

    /* Misc stubs needed by glibc / Chromium */
    table[21]  = sys_access;
    table[89]  = sys_readlink;
    table[157] = sys_prctl;
    table[217] = sys_getdents64;
    table[302] = sys_prlimit64;

    /* Dynamic linker + glibc bootstrap */
    table[25]  = sys_mremap;
    table[28]  = sys_madvise;
    table[32]  = sys_dup;
    table[53]  = sys_socketpair;
    table[62]  = sys_kill;
    table[15]  = sys_rt_sigreturn;
    table[79]  = sys_getcwd;
    table[80]  = sys_chdir;
    table[97]  = sys_getrlimit;
    table[99]  = sys_sysinfo;
    table[160] = sys_setrlimit;
    table[230] = sys_clock_nanosleep;
    table[234] = sys_tgkill;
    table[254] = sys_stub0;    /* inotify_add_watch */
    table[258] = sys_stub0;    /* mkdirat */
    table[262] = sys_newfstatat;
    table[267] = sys_readlinkat;
    table[269] = sys_faccessat;
    table[280] = sys_stub0;    /* utimensat */
    table[283] = sys_stub_fd;  /* timerfd_create */
    table[286] = sys_stub0;    /* timerfd_settime */
    table[289] = sys_stub_fd;  /* signalfd4 */
    table[292] = sys_dup3;
    table[293] = sys_pipe2;
    table[294] = sys_inotify_init1;
    table[318] = sys_getrandom;
    table[332] = sys_statx;
    table[436] = sys_close_range;
}
