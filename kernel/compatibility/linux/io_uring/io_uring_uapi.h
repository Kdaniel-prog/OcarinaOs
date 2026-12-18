#pragma once
/* io_uring UAPI (include/uapi/linux/io_uring.h, Linux 6.18): the subset kernel/compatibility/linux/io_uring*.c implements. */
#include <stdint.h>

/* Submission queue entry: 64 bytes, unions reduced to the members the supported operations read. */
struct io_uring_sqe {
    uint8_t  opcode;
    uint8_t  flags;              /* IOSQE_* */
    uint16_t ioprio;             /* send/recv: IORING_RECVSEND_*, accept: IORING_ACCEPT_* */
    int32_t  fd;                 /* provide/remove buffers: buffer count */
    union {
        uint64_t off;            /* file offset, (uint64_t)-1 = current position; timeout: count; poll update: user_data */
        uint64_t addr2;          /* accept: socklen_t pointer, connect: address length */
    };
    uint64_t addr;               /* buffer, iovec array, sockaddr, timespec or the user_data to cancel */
    uint32_t len;                /* poll add/remove: IORING_POLL_*; async cancel: opcode */
    union {
        uint32_t rw_flags;
        uint32_t fsync_flags;
        uint32_t poll32_events;
        uint32_t msg_flags;
        uint32_t timeout_flags;
        uint32_t accept_flags;
        uint32_t cancel_flags;
    };
    uint64_t user_data;
    union {
        uint16_t buf_index;      /* fixed buffer */
        uint16_t buf_group;      /* provided buffer group */
    } __attribute__((packed));
    uint16_t personality;
    union {
        int32_t  splice_fd_in;
        uint32_t file_index;     /* direct descriptor slot + 1, or IORING_FILE_INDEX_ALLOC */
    };
    uint64_t addr3;
    uint64_t __pad2[1];
};
_Static_assert(sizeof(struct io_uring_sqe) == 64, "io_uring_sqe is 64 bytes");

struct io_uring_cqe {
    uint64_t user_data;
    int32_t  res;
    uint32_t flags;
};

struct io_sqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array, resv1;
    uint64_t user_addr;
};

struct io_cqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags, resv1;
    uint64_t user_addr;
};

struct io_uring_params {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t flags;
    uint32_t sq_thread_cpu;
    uint32_t sq_thread_idle;
    uint32_t features;
    uint32_t wq_fd;
    uint32_t resv[3];
    struct io_sqring_offsets sq_off;
    struct io_cqring_offsets cq_off;
};
_Static_assert(sizeof(struct io_uring_params) == 120, "io_uring_params is 120 bytes");

struct io_uring_getevents_arg {
    uint64_t sigmask;
    uint32_t sigmask_sz;
    uint32_t pad;
    uint64_t ts;
};

struct io_uring_probe_op {
    uint8_t  op;
    uint8_t  resv;
    uint16_t flags;
    uint32_t resv2;
};

struct io_uring_probe {
    uint8_t  last_op;
    uint8_t  ops_len;
    uint16_t resv;
    uint32_t resv2[3];
    struct io_uring_probe_op ops[];
};

/* IORING_REGISTER_FILES_UPDATE */
struct io_uring_files_update {
    uint32_t offset;
    uint32_t resv;
    uint64_t fds;
};

/* IORING_REGISTER_FILES2 and IORING_REGISTER_BUFFERS2 */
struct io_uring_rsrc_register {
    uint32_t nr;
    uint32_t flags;              /* IORING_RSRC_REGISTER_SPARSE */
    uint64_t resv2;
    uint64_t data;
    uint64_t tags;
};

/* IORING_REGISTER_FILES_UPDATE2 and IORING_REGISTER_BUFFERS_UPDATE */
struct io_uring_rsrc_update2 {
    uint32_t offset;
    uint32_t resv;
    uint64_t data;
    uint64_t tags;
    uint32_t nr;
    uint32_t resv2;
};

/* IORING_REGISTER_FILE_ALLOC_RANGE */
struct io_uring_file_index_range {
    uint32_t off;
    uint32_t len;
    uint64_t resv;
};

/* io_uring_setup flags */
#define IORING_SETUP_CQSIZE         (1U << 3)
#define IORING_SETUP_CLAMP          (1U << 4)
#define IORING_SETUP_SUBMIT_ALL     (1U << 7)
#define IORING_SETUP_COOP_TASKRUN   (1U << 8)
#define IORING_SETUP_TASKRUN_FLAG   (1U << 9)
#define IORING_SETUP_SINGLE_ISSUER  (1U << 12)
#define IORING_SETUP_DEFER_TASKRUN  (1U << 13)
#define IORING_SETUP_NO_SQARRAY     (1U << 16)

/* enum io_uring_op */
#define IORING_OP_NOP              0
#define IORING_OP_READV            1
#define IORING_OP_WRITEV           2
#define IORING_OP_FSYNC            3
#define IORING_OP_READ_FIXED       4
#define IORING_OP_WRITE_FIXED      5
#define IORING_OP_POLL_ADD         6
#define IORING_OP_POLL_REMOVE      7
#define IORING_OP_TIMEOUT          11
#define IORING_OP_ACCEPT           13
#define IORING_OP_ASYNC_CANCEL     14
#define IORING_OP_LINK_TIMEOUT     15
#define IORING_OP_CONNECT          16
#define IORING_OP_CLOSE            19
#define IORING_OP_READ             22
#define IORING_OP_WRITE            23
#define IORING_OP_SEND             26
#define IORING_OP_RECV             27
#define IORING_OP_PROVIDE_BUFFERS  31
#define IORING_OP_REMOVE_BUFFERS   32

/* sqe->flags */
#define IOSQE_FIXED_FILE        (1U << 0)
#define IOSQE_IO_DRAIN          (1U << 1)
#define IOSQE_IO_LINK           (1U << 2)
#define IOSQE_IO_HARDLINK       (1U << 3)
#define IOSQE_ASYNC             (1U << 4)
#define IOSQE_BUFFER_SELECT     (1U << 5)
#define IOSQE_CQE_SKIP_SUCCESS  (1U << 6)

#define IORING_FILE_INDEX_ALLOC       (~0U)
#define IORING_FSYNC_DATASYNC         (1U << 0)
#define IORING_TIMEOUT_ABS            (1U << 0)
#define IORING_TIMEOUT_BOOTTIME       (1U << 2)
#define IORING_TIMEOUT_REALTIME       (1U << 3)
#define IORING_TIMEOUT_ETIME_SUCCESS  (1U << 5)
#define IORING_POLL_ADD_MULTI         (1U << 0)
#define IORING_POLL_UPDATE_EVENTS     (1U << 1)
#define IORING_POLL_UPDATE_USER_DATA  (1U << 2)
#define IORING_ASYNC_CANCEL_ALL       (1U << 0)
#define IORING_ASYNC_CANCEL_FD        (1U << 1)
#define IORING_ASYNC_CANCEL_ANY       (1U << 2)
#define IORING_ASYNC_CANCEL_FD_FIXED  (1U << 3)
#define IORING_ASYNC_CANCEL_USERDATA  (1U << 4)
#define IORING_ASYNC_CANCEL_OP        (1U << 5)
#define IORING_RECVSEND_POLL_FIRST    (1U << 0)
#define IORING_RECV_MULTISHOT         (1U << 1)
#define IORING_ACCEPT_MULTISHOT       (1U << 0)

/* cqe->flags */
#define IORING_CQE_F_BUFFER      (1U << 0)
#define IORING_CQE_F_MORE        (1U << 1)
#define IORING_CQE_BUFFER_SHIFT  16

/* mmap offsets */
#define IORING_OFF_SQ_RING    0ULL
#define IORING_OFF_CQ_RING    0x8000000ULL
#define IORING_OFF_SQES       0x10000000ULL
#define IORING_OFF_MMAP_MASK  0xf8000000ULL

/* sq_ring->flags and cq_ring->flags */
#define IORING_SQ_CQ_OVERFLOW        (1U << 1)
#define IORING_SQ_TASKRUN            (1U << 2)
#define IORING_CQ_EVENTFD_DISABLED   (1U << 0)

/* io_uring_enter flags */
#define IORING_ENTER_GETEVENTS  (1U << 0)
#define IORING_ENTER_SQ_WAKEUP  (1U << 1)
#define IORING_ENTER_SQ_WAIT    (1U << 2)
#define IORING_ENTER_EXT_ARG    (1U << 3)

/* io_uring_params->features */
#define IORING_FEAT_SINGLE_MMAP    (1U << 0)
#define IORING_FEAT_NODROP         (1U << 1)
#define IORING_FEAT_SUBMIT_STABLE  (1U << 2)
#define IORING_FEAT_RW_CUR_POS     (1U << 3)
#define IORING_FEAT_FAST_POLL      (1U << 5)
#define IORING_FEAT_POLL_32BITS    (1U << 6)
#define IORING_FEAT_EXT_ARG        (1U << 8)
#define IORING_FEAT_RSRC_TAGS      (1U << 10)
#define IORING_FEAT_CQE_SKIP       (1U << 11)
#define IORING_FEAT_LINKED_FILE    (1U << 12)

/* io_uring_register opcodes */
#define IORING_REGISTER_BUFFERS          0
#define IORING_UNREGISTER_BUFFERS        1
#define IORING_REGISTER_FILES            2
#define IORING_UNREGISTER_FILES          3
#define IORING_REGISTER_EVENTFD          4
#define IORING_UNREGISTER_EVENTFD        5
#define IORING_REGISTER_FILES_UPDATE     6
#define IORING_REGISTER_EVENTFD_ASYNC    7
#define IORING_REGISTER_PROBE            8
#define IORING_REGISTER_FILES2           13
#define IORING_REGISTER_FILES_UPDATE2    14
#define IORING_REGISTER_BUFFERS2         15
#define IORING_REGISTER_BUFFERS_UPDATE   16
#define IORING_REGISTER_FILE_ALLOC_RANGE 25
#define IO_URING_OP_SUPPORTED            (1U << 0)
#define IORING_RSRC_REGISTER_SPARSE      (1U << 0)
#define IORING_REGISTER_FILES_SKIP       (-2)

/* read/write rw_flags (include/uapi/linux/fs.h) */
#define RWF_HIPRI   0x00000001
#define RWF_DSYNC   0x00000002
#define RWF_SYNC    0x00000004
#define RWF_NOWAIT  0x00000008
#define RWF_APPEND  0x00000010
