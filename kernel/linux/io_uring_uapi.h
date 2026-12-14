#pragma once
/* io_uring UAPI (include/uapi/linux/io_uring.h, Linux 6.8): the subset kernel/linux/io_uring.c implements. */
#include <stdint.h>

/* Submission queue entry: 64 bytes, unions reduced to the members the supported operations read. */
struct io_uring_sqe {
    uint8_t  opcode;
    uint8_t  flags;              /* IOSQE_* */
    uint16_t ioprio;             /* send/recv: IORING_RECVSEND_*, accept: IORING_ACCEPT_* */
    int32_t  fd;
    union {
        uint64_t off;            /* file offset, (uint64_t)-1 = current position; timeout: completion count */
        uint64_t addr2;          /* accept: socklen_t pointer, connect: address length */
    };
    uint64_t addr;               /* buffer, iovec array, sockaddr, timespec or poll_remove user_data */
    uint32_t len;
    union {
        uint32_t rw_flags;
        uint32_t fsync_flags;
        uint32_t poll32_events;
        uint32_t msg_flags;
        uint32_t timeout_flags;
        uint32_t accept_flags;
    };
    uint64_t user_data;
    uint16_t buf_index;
    uint16_t personality;
    uint32_t file_index;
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
#define IORING_OP_NOP          0
#define IORING_OP_READV        1
#define IORING_OP_WRITEV       2
#define IORING_OP_FSYNC        3
#define IORING_OP_POLL_ADD     6
#define IORING_OP_POLL_REMOVE  7
#define IORING_OP_TIMEOUT      11
#define IORING_OP_ACCEPT       13
#define IORING_OP_CONNECT      16
#define IORING_OP_CLOSE        19
#define IORING_OP_READ         22
#define IORING_OP_WRITE        23
#define IORING_OP_SEND         26
#define IORING_OP_RECV         27

/* sqe->flags */
#define IOSQE_ASYNC             (1U << 4)
#define IOSQE_CQE_SKIP_SUCCESS  (1U << 6)

#define IORING_FSYNC_DATASYNC         (1U << 0)
#define IORING_TIMEOUT_ABS            (1U << 0)
#define IORING_TIMEOUT_BOOTTIME       (1U << 2)
#define IORING_TIMEOUT_REALTIME       (1U << 3)
#define IORING_TIMEOUT_ETIME_SUCCESS  (1U << 5)
#define IORING_RECVSEND_POLL_FIRST    (1U << 0)

/* mmap offsets */
#define IORING_OFF_SQ_RING    0ULL
#define IORING_OFF_CQ_RING    0x8000000ULL
#define IORING_OFF_SQES       0x10000000ULL
#define IORING_OFF_MMAP_MASK  0xf8000000ULL

/* sq_ring->flags */
#define IORING_SQ_CQ_OVERFLOW  (1U << 1)
#define IORING_SQ_TASKRUN      (1U << 2)

/* io_uring_enter flags */
#define IORING_ENTER_GETEVENTS  (1U << 0)
#define IORING_ENTER_SQ_WAKEUP  (1U << 1)
#define IORING_ENTER_SQ_WAIT    (1U << 2)
#define IORING_ENTER_EXT_ARG    (1U << 3)

/* io_uring_params->features */
#define IORING_FEAT_SINGLE_MMAP  (1U << 0)
#define IORING_FEAT_NODROP       (1U << 1)
#define IORING_FEAT_RW_CUR_POS   (1U << 3)
#define IORING_FEAT_FAST_POLL    (1U << 5)
#define IORING_FEAT_POLL_32BITS  (1U << 6)
#define IORING_FEAT_EXT_ARG      (1U << 8)
#define IORING_FEAT_CQE_SKIP     (1U << 11)

#define IORING_REGISTER_PROBE   8
#define IO_URING_OP_SUPPORTED   (1U << 0)

/* read/write rw_flags (include/uapi/linux/fs.h) */
#define RWF_HIPRI   0x00000001
#define RWF_NOWAIT  0x00000008
