/* kernel/block/queue/request_queue.h — block-layer internal: one request queue per disk (see docs/drivers/storage.md, "Request queues"). */
#pragma once
#include "block/block.h"

struct block_request_queue {
    uint32_t          depth;
    volatile uint32_t free_tags;          /* bit n set: tag n is free */
    volatile uint32_t stop_count;         /* suspend, power-off or a partition rescan: new requests wait */
    volatile uint32_t dead;               /* the disk was removed: new requests fail */
    volatile uint32_t injected_timeouts;  /* io-timeout-fail: commands left to drop */
    uint32_t          timeout_ticks;      /* queue/io_timeout */
    uint32_t          in_flight_logged;   /* the largest power of two of requests in flight logged so far */
    uint32_t          references;         /* the disk's, plus one per completion in progress */
    wait_queue_t      tag_wait_queue;     /* a tag frees, the queue restarts or dies */
    block_request_t  *requests[BLOCK_QUEUE_DEPTH_MAXIMUM];   /* allocated on first use of the tag */
};

/* One read, write, flush or discard of a whole-disk range; data is the caller's buffer for reads and writes. */
typedef struct {
    block_operation_t operation;
    uint64_t          first_sector;
    uint64_t          sector_count;
    uint8_t          *data;
    uint8_t           ignore_stop;   /* the flush of a suspend or power-off passes the stopped queue */
} block_command_t;

block_request_queue_t *block_queue_create(const block_device_t *disk);
void block_queue_release(block_request_queue_t *queue);
/* Splits a read or write into requests and keeps several in flight; 0 or -1. */
int  block_queue_transfer(block_device_t *disk, const block_command_t *command);
/* One flush or discard request; 0 or -1. */
int  block_queue_execute(block_device_t *disk, const block_command_t *command);
/* New requests wait from block_queue_stop until the matching block_queue_start; block_queue_drain waits for every request in flight. */
void block_queue_stop(block_request_queue_t *queue);
void block_queue_start(block_request_queue_t *queue);
void block_queue_drain(block_request_queue_t *queue);
/* Removal: requests waiting for a tag fail, then the queue drains. */
void block_queue_kill(block_request_queue_t *queue);
