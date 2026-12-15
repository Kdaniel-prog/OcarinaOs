/*
 * distribution/userspace/libc/syscall.h — freestanding Linux syscall wrappers for OcarinaOs
 *
 * These inline helpers use the x86_64 SYSCALL instruction directly.
 * No libc dependency — suitable for -ffreestanding -nostdlib binaries.
 */
#pragma once
#include <stdint.h>

/* ── Raw syscall primitive ───────────────────────────────────────────────── */

static inline int64_t syscall6(int64_t nr,
                                int64_t a1, int64_t a2, int64_t a3,
                                int64_t a4, int64_t a5, int64_t a6) {
    int64_t ret;
    register int64_t _a4 __asm__("r10") = a4;
    register int64_t _a5 __asm__("r8")  = a5;
    register int64_t _a6 __asm__("r9")  = a6;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(_a4), "r"(_a5), "r"(_a6)
        : "rcx", "r11", "memory"
    );
    return ret;
}

#define sc0(n)                syscall6((n),0,0,0,0,0,0)
#define sc1(n,a)              syscall6((n),(int64_t)(a),0,0,0,0,0)
#define sc2(n,a,b)            syscall6((n),(int64_t)(a),(int64_t)(b),0,0,0,0)
#define sc3(n,a,b,c)          syscall6((n),(int64_t)(a),(int64_t)(b),(int64_t)(c),0,0,0)
#define sc4(n,a,b,c,d)        syscall6((n),(int64_t)(a),(int64_t)(b),(int64_t)(c),(int64_t)(d),0,0)
#define sc5(n,a,b,c,d,e)      syscall6((n),(int64_t)(a),(int64_t)(b),(int64_t)(c),(int64_t)(d),(int64_t)(e),0)
#define sc6(n,a,b,c,d,e,f)    syscall6((n),(int64_t)(a),(int64_t)(b),(int64_t)(c),(int64_t)(d),(int64_t)(e),(int64_t)(f))

/* ── Syscall numbers (Linux x86_64) ─────────────────────────────────────── */

#define SYS_read         0
#define SYS_write        1
#define SYS_open         2
#define SYS_close        3
#define SYS_poll         7
#define SYS_mmap         9
#define SYS_munmap      11
#define SYS_exit        60
#define SYS_socket      41
#define SYS_connect     42
#define SYS_accept      43
#define SYS_sendto      44
#define SYS_recvfrom    45
#define SYS_bind        49
#define SYS_listen      50
#define SYS_unlink      87
#define SYS_sched_yield 24
#define SYS_shm_create  400   /* OcarinaOs custom */

/* ── poll structs ────────────────────────────────────────────────────────── */

typedef struct { int32_t fd; int16_t events; int16_t revents; } pollfd_t;
#define POLLIN  0x001
#define POLLOUT 0x004
#define POLLERR 0x008
#define POLLHUP 0x010

/* ── mmap flags ──────────────────────────────────────────────────────────── */

#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define MAP_SHARED  0x01
#define MAP_PRIVATE 0x02
#define MAP_ANON    0x20

/* ── AF_UNIX ─────────────────────────────────────────────────────────────── */

#define AF_UNIX     1
#define SOCK_STREAM 1

#define UNIX_PATH_MAX 108
typedef struct { uint16_t sun_family; char sun_path[UNIX_PATH_MAX]; } sockaddr_un_t;

/* ── Inline wrappers ─────────────────────────────────────────────────────── */

static inline int64_t sys_write(int fd, const void *buf, uint64_t n) {
    return sc3(SYS_write, fd, buf, n);
}
static inline int64_t sys_read(int fd, void *buf, uint64_t n) {
    return sc3(SYS_read, fd, buf, n);
}
static inline int64_t sys_open(const char *path, int flags) {
    return sc2(SYS_open, path, flags);
}
static inline void sys_close(int fd) {
    sc1(SYS_close, fd);
}
static inline void sys_exit(int code) {
    sc1(SYS_exit, code);
    __builtin_unreachable();
}
static inline void sys_yield(void) {
    sc0(SYS_sched_yield);
}
static inline int64_t sys_poll(pollfd_t *fds, uint64_t nfds, int timeout_ms) {
    return sc3(SYS_poll, fds, nfds, timeout_ms);
}
static inline void *sys_mmap(void *addr, uint64_t len, int prot, int flags,
                              int fd, int64_t offset) {
    return (void *)sc6(SYS_mmap, addr, len, prot, flags, fd, offset);
}
static inline int64_t sys_munmap(void *addr, uint64_t len) {
    return sc2(SYS_munmap, addr, len);
}
static inline int64_t sys_socket(int dom, int type, int proto) {
    return sc3(SYS_socket, dom, type, proto);
}
static inline int64_t sys_bind(int fd, const sockaddr_un_t *addr, uint64_t len) {
    return sc3(SYS_bind, fd, addr, len);
}
static inline int64_t sys_listen(int fd, int backlog) {
    return sc2(SYS_listen, fd, backlog);
}
static inline int64_t sys_accept(int fd) {
    return sc3(SYS_accept, fd, 0, 0);
}
static inline int64_t sys_connect(int fd, const sockaddr_un_t *addr, uint64_t len) {
    return sc3(SYS_connect, fd, addr, len);
}
static inline int64_t sys_send(int fd, const void *buf, uint64_t len) {
    return sc3(SYS_sendto, fd, buf, len);
}
static inline int64_t sys_recv(int fd, void *buf, uint64_t len) {
    return sc3(SYS_recvfrom, fd, buf, len);
}
static inline int64_t sys_unlink(const char *path) {
    return sc1(SYS_unlink, path);
}
static inline int64_t sys_shm_create(const char *name, uint64_t size) {
    return sc2(SYS_shm_create, name, size);
}

/* ── Minimal string helpers (no libc) ───────────────────────────────────── */

static inline void mem_set(void *dst, int val, uint64_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint64_t i = 0; i < n; i++) p[i] = (uint8_t)val;
}

static inline uint64_t str_len(const char *s) {
    uint64_t n = 0;
    while (s[n]) n++;
    return n;
}

static inline void str_copy(char *dst, const char *src) {
    while ((*dst++ = *src++));
}

static inline int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static inline void serial_log(const char *msg) {
    sys_write(2, msg, str_len(msg));
}

/* uint32 → decimal string in buf, returns pointer past last written char */
static inline char *u32_to_dec(char *buf, uint32_t v) {
    char tmp[12]; int n = 0;
    if (!v) { *buf++ = '0'; return buf; }
    while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    for (int i = n - 1; i >= 0; i--) *buf++ = tmp[i];
    return buf;
}
