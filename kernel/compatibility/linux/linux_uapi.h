#pragma once
/* Linux x86_64 UAPI constants and structures; every value matches the Linux UAPI headers. */
#include <stdint.h>

/* ── errno (asm-generic/errno-base.h, errno.h) ── */
#define EPERM            1
#define ENOENT           2
#define ESRCH            3
#define EINTR            4
#define EIO              5
#define ENXIO            6
#define E2BIG            7
#define ENOEXEC          8
#define EBADF            9
#define ECHILD          10
#define EAGAIN          11
#define ENOMEM          12
#define EACCES          13
#define EFAULT          14
#define EBUSY           16
#define EEXIST          17
#define ENODEV          19
#define ENOTDIR         20
#define EISDIR          21
#define EINVAL          22
#define ENFILE          23
#define EMFILE          24
#define ENOTTY          25
#define EFBIG           27
#define ENOSPC          28
#define ESPIPE          29
#define EROFS           30
#define EPIPE           32
#define EDOM            33
#define ERANGE          34
#define EDEADLK         35
#define ENAMETOOLONG    36
#define ENOLCK          37
#define ENOSYS          38
#define ELOOP           40
#define ETIME           62
#define ENONET          64
#define EPROTO          71
#define EOVERFLOW       75
#define EBADFD          77
#define ENOTSOCK        88
#define EDESTADDRREQ    89
#define EMSGSIZE        90
#define EPROTOTYPE      91
#define ENOPROTOOPT     92
#define EPROTONOSUPPORT 93
#define ESOCKTNOSUPPORT 94
#define EOPNOTSUPP      95
#define EAFNOSUPPORT    97
#define EADDRINUSE      98
#define EADDRNOTAVAIL   99
#define ENETDOWN       100
#define ENETUNREACH    101
#define ECONNABORTED   103
#define ECONNRESET     104
#define ENOBUFS        105
#define ETOOMANYREFS   109
#define EISCONN        106
#define ENOTCONN       107
#define ESHUTDOWN      108
#define ETIMEDOUT      110
#define ECONNREFUSED   111
#define EHOSTDOWN      112
#define EHOSTUNREACH   113
#define EALREADY       114
#define EINPROGRESS    115
#define EOWNERDEAD     130
#define ECANCELED      125
#define ERESTARTSYS    512   /* kernel internal: restart if the handler has SA_RESTART */
#define ERESTARTNOINTR 513   /* kernel internal: always restart after the handler */

/* ── ioctl numbers (asm-generic/ioctl.h) ── */
#define LINUX_IOC_WRITE 1U   /* _IOC_WRITE: userspace writes, the kernel reads */
#define LINUX_IOC_READ  2U   /* _IOC_READ: the kernel writes back */
#define LINUX_IOC(direction, type, number, size) \
    (((uint32_t)(direction) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)(type) << 8) | (uint32_t)(number))
#define LINUX_IOR(type, number, size)  LINUX_IOC(LINUX_IOC_READ, type, number, size)
#define LINUX_IOW(type, number, size)  LINUX_IOC(LINUX_IOC_WRITE, type, number, size)
#define LINUX_IOWR(type, number, size) LINUX_IOC(LINUX_IOC_READ | LINUX_IOC_WRITE, type, number, size)

/* ── open / fcntl (asm-generic/fcntl.h) ── */
#define O_ACCMODE      0x00000003
#define O_RDONLY       0x00000000
#define O_WRONLY       0x00000001
#define O_RDWR         0x00000002
#define O_CREAT        0x00000040
#define O_EXCL         0x00000080
#define O_TRUNC        0x00000200
#define O_APPEND       0x00000400
#define O_NOCTTY       0x00000100
#define O_NONBLOCK     0x00000800
#define O_DIRECTORY    0x00010000
#define O_NOFOLLOW     0x00020000
#define O_CLOEXEC      0x00080000
#define O_PATH         0x00200000
#define F_DUPFD        0
#define F_GETFD        1
#define F_SETFD        2
#define F_GETFL        3
#define F_SETFL        4
#define F_GETLK        5
#define F_SETLK        6
#define F_SETLKW       7
#define F_OFD_GETLK    36
#define F_OFD_SETLK    37
#define F_OFD_SETLKW   38
#define F_DUPFD_CLOEXEC 1030
#define F_ADD_SEALS    1033
#define F_GET_SEALS    1034
#define F_RDLCK        0
#define F_WRLCK        1
#define F_UNLCK        2
#define LOCK_SH        1
#define LOCK_EX        2
#define LOCK_NB        4
#define LOCK_UN        8
/* struct flock64 has the same layout on x86_64. */
struct flock { int16_t l_type; int16_t l_whence; int64_t l_start; int64_t l_len; int32_t l_pid; };
#define FD_CLOEXEC     1
#define AT_FDCWD            (-100)
#define AT_EACCESS          0x200
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EMPTY_PATH       0x1000
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* ── stat (asm/stat.h for x86_64) ── */
struct stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    uint64_t st_atime;
    uint64_t st_atime_nsec;
    uint64_t st_mtime;
    uint64_t st_mtime_nsec;
    uint64_t st_ctime;
    uint64_t st_ctime_nsec;
    int64_t  __unused[3];
};

struct statfs {
    int64_t  f_type, f_bsize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen, f_frsize, f_flags, f_spare[4];
};
#define ST_RDONLY 1
#define ANONYMOUS_INODE_FILESYSTEM_MAGIC 0x09041934   /* f_type of pipes, sockets, eventfds: files with no volume */
#define FALLOC_FL_KEEP_SIZE      0x01
#define FALLOC_FL_PUNCH_HOLE     0x02
#define FALLOC_FL_ZERO_RANGE     0x10

struct statx_timestamp { int64_t tv_sec; uint32_t tv_nsec; int32_t __reserved; };
struct statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct statx_timestamp stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t __spare2[14];
};
#define STATX_BASIC_STATS 0x000007FF

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

/* ── time ── */
struct timespec { int64_t tv_sec; int64_t tv_nsec; };
struct timeval  { int64_t tv_sec; int64_t tv_usec; };
struct timezone { int32_t tz_minuteswest; int32_t tz_dsttime; };
/* struct __kernel_timex (adjtimex, clock_adjtime): 208 bytes. */
struct timex {
    uint32_t modes; int32_t padding0;
    int64_t  offset, freq, maxerror, esterror;
    int32_t  status; int32_t padding1;
    int64_t  constant, precision, tolerance;
    struct timeval time;
    int64_t  tick, ppsfreq, jitter;
    int32_t  shift; int32_t padding2;
    int64_t  stabil, jitcnt, calcnt, errcnt, stbcnt;
    int32_t  tai;
    int32_t  padding3[11];
};
struct itimerspec { struct timespec it_interval; struct timespec it_value; };
#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_BOOTTIME           7
#define TIMER_ABSTIME            1

/* ── poll / select / epoll ── */
struct pollfd { int32_t fd; int16_t events; int16_t revents; };
#define POLLIN     0x0001
#define POLLPRI    0x0002
#define POLLOUT    0x0004
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020
#define POLLRDNORM 0x0040
#define POLLWRNORM 0x0100
#define POLLRDHUP  0x2000
#define FD_SETSIZE 1024
struct epoll_event { uint32_t events; uint64_t data; } __attribute__((packed));
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLET      (1U << 31)
#define EPOLLONESHOT (1U << 30)
#define EPOLLWAKEUP  (1U << 29)
#define EPOLLEXCLUSIVE (1U << 28)

/* ── signals (asm/signal.h, asm-generic/siginfo.h) ── */
#define SIGHUP     1
#define SIGINT     2
#define SIGQUIT    3
#define SIGILL     4
#define SIGTRAP    5
#define SIGABRT    6
#define SIGBUS     7
#define SIGFPE     8
#define SIGKILL    9
#define SIGTERM   15
#define SIGSEGV   11
#define SIGPIPE   13
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGURG    23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGWINCH  28
#define SIGSYS    31
#define SIGRTMIN  32   /* kernel value; glibc reserves 32 and 33 for itself */
#define LINUX_SIGNAL_COUNT 64
#define SIG_DFL   0
#define SIG_IGN   1
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_ONSTACK   0x08000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000U
#define SS_ONSTACK  1
#define SS_DISABLE  2
#define MINSIGSTKSZ 2048
#define SI_USER     0
#define SI_KERNEL   0x80
#define SI_QUEUE    (-1)
#define SI_TKILL    (-6)
#define SEGV_MAPERR 1
#define SEGV_ACCERR 2
#define CLD_EXITED  1
#define CLD_KILLED  2
#define CLD_STOPPED   5
#define CLD_CONTINUED 6
#define ILL_ILLOPN  2
#define FPE_INTDIV  1

struct kernel_sigaction {
    uint64_t sa_handler;
    uint64_t sa_flags;
    uint64_t sa_restorer;
    uint64_t sa_mask;
};

typedef struct {
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  __pad;
    uint64_t ss_size;
} stack_t;

typedef struct {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    int32_t __pad;
    union {
        struct { int32_t si_pid; uint32_t si_uid; int32_t si_status; } child;   // kill, SIGCHLD
        struct { int32_t si_pid; uint32_t si_uid; uint64_t si_value; } queued;  // sigqueue, real-time signals
        struct { uint64_t si_addr; } fault;                                    // SIGSEGV, SIGILL...
        uint8_t __size[112];
    } fields;
} siginfo_t;

struct sigcontext {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip;
    uint64_t eflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2;
    uint64_t fpstate;
    uint64_t reserved1[8];
};

struct ucontext {
    uint64_t          uc_flags;
    uint64_t          uc_link;
    stack_t           uc_stack;
    struct sigcontext uc_mcontext;
    uint64_t          uc_sigmask;
};

/* ── process ── */
#define CSIGNAL              0x000000FF
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_PTRACE         0x00002000
#define CLONE_VFORK          0x00004000
#define CLONE_PARENT         0x00008000
#define CLONE_THREAD         0x00010000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000
#define CLONE_UNTRACED       0x00800000
#define CLONE_NEWUTS         0x04000000ULL
#define CLONE_NEWIPC         0x08000000ULL
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_IO             0x80000000ULL
#define CLONE_NEWCGROUP      0x02000000ULL
#define CLONE_CLEAR_SIGHAND  0x100000000ULL
#define CLONE_INTO_CGROUP    0x200000000ULL
#define ADDR_NO_RANDOMIZE    0x0040000
#define PERSONALITY_QUERY    0xFFFFFFFFU
struct clone_args {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;   /* CLONE_ARGS_SIZE_VER1 (80 bytes) and VER2 (88) */
};
#define WNOHANG    0x00000001
#define WUNTRACED  0x00000002
#define WCONTINUED 0x00000008
#define WEXITED    0x00000004
#define WNOWAIT    0x01000000
#define __WNOTHREAD 0x20000000
#define __WALL     0x40000000
#define __WCLONE   0x80000000
#define P_ALL  0
#define P_PID  1
#define P_PGID 2
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004
#define FUTEX_WAIT          0
#define FUTEX_WAKE          1
#define FUTEX_REQUEUE       3
#define FUTEX_CMP_REQUEUE   4
#define FUTEX_WAKE_OP       5
#define FUTEX_LOCK_PI       6
#define FUTEX_UNLOCK_PI     7
#define FUTEX_TRYLOCK_PI    8
#define FUTEX_WAIT_BITSET   9
#define FUTEX_WAKE_BITSET  10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12
#define FUTEX_LOCK_PI2      13
#define FUTEX_PRIVATE_FLAG  128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_BITSET_MATCH_ANY 0xFFFFFFFFU
#define FUTEX_WAITERS       0x80000000U
#define FUTEX_OWNER_DIED    0x40000000U
#define FUTEX_TID_MASK      0x3FFFFFFFU
#define ROBUST_LIST_LIMIT   2048
#define FUTEX2_SIZE_U32     0x02
#define FUTEX2_SIZE_MASK    0x03
#define FUTEX2_NUMA         0x04
#define FUTEX2_MPOL         0x08
#define FUTEX2_PRIVATE      128
#define FUTEX2_VALID_MASK   (FUTEX2_SIZE_MASK | FUTEX2_NUMA | FUTEX2_MPOL | FUTEX2_PRIVATE)
#define FUTEX_WAITV_MAX     128
struct futex_waitv { uint64_t value; uint64_t address; uint32_t flags; uint32_t reserved; };
struct rlimit { uint64_t rlim_cur; uint64_t rlim_max; };
#define RLIM_INFINITY  (~0ULL)
#define RLIMIT_CPU     0
#define RLIMIT_FSIZE   1
#define RLIMIT_DATA    2
#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#define RLIMIT_RSS     5
#define RLIMIT_NPROC   6
#define RLIMIT_NOFILE  7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS      9
#define RLIMIT_LOCKS   10
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE 12
#define RLIMIT_NICE    13
#define RLIMIT_RTPRIO  14
#define RLIMIT_RTTIME  15
#define RLIM_NLIMITS   16
struct rusage {
    struct timeval ru_utime, ru_stime;
    int64_t ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt, ru_nswap;
    int64_t ru_inblock, ru_oublock, ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw;
};
struct tms { int64_t tms_utime, tms_stime, tms_cutime, tms_cstime; };
#define USER_HZ 100   /* clock ticks per second of times(2) and /proc */
struct utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
struct sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    char     _f[4];
};

/* ── memory ── */
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define MAP_SHARED          0x01
#define MAP_PRIVATE         0x02
#define MAP_SHARED_VALIDATE 0x03
#define MAP_TYPE            0x0F
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define MAP_GROWSDOWN       0x0100
#define MAP_NORESERVE       0x4000
#define MAP_FIXED_NOREPLACE 0x100000
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED   2
#define MADV_DONTNEED  4
#define MADV_FREE      8
#define MLOCK_ONFAULT  1
#define MCL_CURRENT    1
#define MCL_FUTURE     2
#define MCL_ONFAULT    4
#define CLOSE_RANGE_UNSHARE 2
#define CLOSE_RANGE_CLOEXEC 4
#define MS_ASYNC       1
#define MS_INVALIDATE  2
#define MS_SYNC        4

/* ── terminal ioctls (asm-generic/ioctls.h, termbits.h) ── */
#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TCSBRK     0x5409
#define TCFLSH     0x540B
#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCOUTQ   0x5411
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define FIONREAD   0x541B
#define TIOCINQ    FIONREAD
#define TIOCNOTTY  0x5422
#define TIOCGSID   0x5429
#define TIOCGPTN   0x80045430
#define TIOCSPTLCK 0x40045431
#define TIOCGPTLCK 0x80045439
#define TIOCGPTPEER 0x5441
#define TCIFLUSH   0
#define TCOFLUSH   1
#define TCIOFLUSH  2
#define FIONBIO    0x5421
#define FIONCLEX   0x5450
#define FIOCLEX    0x5451
struct winsize { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; };
struct termios { uint32_t c_iflag, c_oflag, c_cflag, c_lflag; uint8_t c_line; uint8_t c_cc[19]; };
#define ISTRIP 0000040
#define INLCR  0000100
#define IGNCR  0000200
#define ICRNL  0000400
#define IXON   0002000
#define OPOST  0000001
#define ONLCR  0000004
#define B38400 0000017
#define CS8    0000060
#define CREAD  0000200
#define HUPCL  0002000
#define ISIG   0000001
#define ICANON 0000002
#define ECHO   0000010
#define ECHOE  0000020
#define ECHOK  0000040
#define ECHONL 0000100
#define NOFLSH 0000200
#define TOSTOP 0000400
#define ECHOCTL 0001000
#define ECHOKE 0004000
#define IEXTEN 0100000
#define VINTR  0
#define VQUIT  1
#define VERASE 2
#define VKILL  3
#define VEOF   4
#define VTIME  5
#define VMIN   6
#define VSTART 8
#define VSTOP  9
#define VSUSP  10
#define VEOL   11
#define VREASE 12
#define VDISCARD 13
#define VWERASE 14
#define VLNEXT 15
#define VEOL2  16

/* ── sockets ── */
#define AF_UNSPEC  0
#define AF_UNIX    1
#define AF_INET    2
#define AF_INET6   10
#define AF_NETLINK 16
#define AF_PACKET  17
#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_RAW       3
#define SOCK_TYPE_MASK 0xF
#define SOCK_NONBLOCK  O_NONBLOCK
#define SOCK_CLOEXEC   O_CLOEXEC
#define SOL_SOCKET 1
#define SCM_RIGHTS 1
#define SCM_CREDENTIALS 2
#define SO_DEBUG       1
#define SO_REUSEADDR   2
#define SO_TYPE        3
#define SO_ERROR       4
#define SO_DONTROUTE   5
#define SO_BROADCAST   6
#define SO_SNDBUF      7
#define SO_RCVBUF      8
#define SO_KEEPALIVE   9
#define SO_OOBINLINE   10
#define SO_LINGER      13
#define SO_REUSEPORT   15
#define SO_PASSCRED    16
#define SO_PEERCRED    17
#define SO_RCVLOWAT    18
#define SO_SNDLOWAT    19
#define SO_RCVTIMEO    20
#define SO_SNDTIMEO    21
#define SO_BINDTODEVICE 25
#define SO_TIMESTAMP   29
#define SO_ACCEPTCONN  30
#define SO_SNDBUFFORCE 32
#define SO_RCVBUFFORCE 33
#define SO_PROTOCOL    38
#define SO_DOMAIN      39
#define SHUT_RD   0
#define SHUT_WR   1
#define SHUT_RDWR 2
#define MSG_OOB           0x1
#define MSG_PEEK          0x2
#define MSG_CTRUNC        0x8
#define MSG_TRUNC         0x20
#define MSG_DONTWAIT      0x40
#define MSG_EOR           0x80
#define MSG_WAITALL       0x100
#define MSG_NOSIGNAL      0x4000
#define MSG_MORE          0x8000
#define MSG_WAITFORONE    0x10000
#define MSG_CMSG_CLOEXEC  0x40000000
struct iovec { uint64_t iov_base; uint64_t iov_len; };
struct linger { int32_t l_onoff; int32_t l_linger; };
struct msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t __pad1;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t  msg_flags;
    uint32_t __pad2;
};
struct mmsghdr { struct msghdr msg_hdr; uint32_t msg_len; uint32_t __pad; };
struct cmsghdr { uint64_t cmsg_len; int32_t cmsg_level; int32_t cmsg_type; };
#define CMSG_ALIGN(length) (((length) + 7) & ~7ULL)
#define CMSG_LEN(length)   (sizeof(struct cmsghdr) + (length))
#define CMSG_SPACE(length) (sizeof(struct cmsghdr) + CMSG_ALIGN(length))

struct ucred {
    int32_t  pid;
    uint32_t uid;
    uint32_t gid;
};
struct sockaddr_un { uint16_t sun_family; char sun_path[108]; };
struct sockaddr_in { uint16_t sin_family; uint16_t sin_port; uint32_t sin_addr; uint8_t sin_zero[8]; };
struct sockaddr_in6 { uint16_t sin6_family; uint16_t sin6_port; uint32_t sin6_flowinfo; uint8_t sin6_addr[16]; uint32_t sin6_scope_id; };

/* TCP_INFO (include/uapi/linux/tcp.h, Linux 6.18). */
#define TCPI_OPT_TIMESTAMPS 1
#define TCPI_OPT_SACK       2
#define TCPI_OPT_WSCALE     4
struct tcp_info {
    uint8_t  tcpi_state, tcpi_ca_state, tcpi_retransmits, tcpi_probes, tcpi_backoff, tcpi_options;
    uint8_t  tcpi_snd_wscale : 4, tcpi_rcv_wscale : 4;
    uint8_t  tcpi_delivery_rate_app_limited : 1, tcpi_fastopen_client_fail : 2;
    uint32_t tcpi_rto, tcpi_ato, tcpi_snd_mss, tcpi_rcv_mss;
    uint32_t tcpi_unacked, tcpi_sacked, tcpi_lost, tcpi_retrans, tcpi_fackets;
    uint32_t tcpi_last_data_sent, tcpi_last_ack_sent, tcpi_last_data_recv, tcpi_last_ack_recv;
    uint32_t tcpi_pmtu, tcpi_rcv_ssthresh, tcpi_rtt, tcpi_rttvar, tcpi_snd_ssthresh, tcpi_snd_cwnd, tcpi_advmss, tcpi_reordering;
    uint32_t tcpi_rcv_rtt, tcpi_rcv_space;
    uint32_t tcpi_total_retrans;
    uint64_t tcpi_pacing_rate, tcpi_max_pacing_rate, tcpi_bytes_acked, tcpi_bytes_received;
    uint32_t tcpi_segs_out, tcpi_segs_in;
    uint32_t tcpi_notsent_bytes, tcpi_min_rtt, tcpi_data_segs_in, tcpi_data_segs_out;
    uint64_t tcpi_delivery_rate, tcpi_busy_time, tcpi_rwnd_limited, tcpi_sndbuf_limited;
    uint32_t tcpi_delivered, tcpi_delivered_ce;
    uint64_t tcpi_bytes_sent, tcpi_bytes_retrans;
    uint32_t tcpi_dsack_dups, tcpi_reord_seen, tcpi_rcv_ooopack, tcpi_snd_wnd, tcpi_rcv_wnd, tcpi_rehash;
    uint16_t tcpi_total_rto, tcpi_total_rto_recoveries;
    uint32_t tcpi_total_rto_time, tcpi_received_ce;
    uint32_t tcpi_delivered_e1_bytes, tcpi_delivered_e0_bytes, tcpi_delivered_ce_bytes;
    uint32_t tcpi_received_e1_bytes, tcpi_received_e0_bytes, tcpi_received_ce_bytes;
    uint16_t tcpi_accecn_fail_mode, tcpi_accecn_opt_seen;
};
#define SIN6_LEN_RFC2133 24   /* the old sockaddr_in6 without sin6_scope_id, still accepted */

/* ── event file descriptors ── */
#define EFD_SEMAPHORE      1
#define TFD_TIMER_ABSTIME  1
#define MFD_CLOEXEC        1
