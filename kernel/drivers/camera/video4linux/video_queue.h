/* kernel/drivers/camera/video4linux/video_queue.h — V4L2 capture buffer queue like Linux videobuf2: MMAP buffers, QBUF/DQBUF, dma-buf export (see docs/drivers/camera.md). */
#pragma once
#include <stdint.h>
#include "v4l2_uapi.h"
#include "vfs/vfs.h"
#include "mm/physical/page_runs.h"
#include "hal/cpu/spinlock.h"
#include "lib/locks/sleep_lock.h"
#include "compatibility/linux/process/wait.h"

#define VIDEO_QUEUE_MAXIMUM_BUFFERS      32            /* Linux UVC_MAX_VIDEO_BUFFERS */
#define VIDEO_QUEUE_MAXIMUM_BUFFER_BYTES (32u << 20)   /* one 4K YUYV frame fits */

typedef enum { VIDEO_BUFFER_DEQUEUED, VIDEO_BUFFER_QUEUED, VIDEO_BUFFER_ACTIVE, VIDEO_BUFFER_DONE } video_buffer_state_t;

/* The node is what mmap and dma-buf fds reach: the queue, every mapping and every exported fd hold a reference. */
typedef struct video_buffer {
    vnode_t  node;
    page_runs_t memory;
    uint32_t index;
    uint32_t capacity;              /* sizeimage when allocated */
    uint32_t bytes_used;            /* written by the driver alone while the buffer is active */
    uint32_t sequence;
    uint8_t  error;
    video_buffer_state_t state;
    uint64_t timestamp;             /* monotonic nanoseconds of the frame's first payload */
    struct video_buffer *next;      /* on the queued or the done list */
} video_buffer_t;

typedef struct {
    video_buffer_t *first;
    video_buffer_t *last;
} video_buffer_list_t;

/* buffers, count and owner change under the device lock while not streaming (buffers and count also under lock, for mmap); lock (irqsave) guards the rest. */
typedef struct {
    spinlock_t lock;
    video_buffer_t *buffers[VIDEO_QUEUE_MAXIMUM_BUFFERS];
    uint32_t count;
    const void *owner;              /* open file that allocated the buffers (Linux vb2 queue owner) */
    video_buffer_list_t queued;     /* QBUF order, waiting for a frame */
    video_buffer_list_t done;       /* filled, waiting for DQBUF */
    uint8_t  streaming;
    uint8_t  error;                 /* unplugged or the transfers failed: waiters return, DQBUF is EIO until STREAMOFF */
    uint32_t sequence;              /* frames begun since STREAMON, delivered or dropped */
    linux_wait_queue_t done_queue;
} video_queue_t;

/* ioctls, with the device lock held. */
int  video_queue_request(video_queue_t *queue, struct v4l2_requestbuffers *request, uint32_t buffer_bytes);
int  video_queue_query(video_queue_t *queue, struct v4l2_buffer *buffer);
int  video_queue_enqueue(video_queue_t *queue, struct v4l2_buffer *buffer);
/* Sleeps without lock until a buffer is done, unless nonblocking. */
int  video_queue_dequeue(video_queue_t *queue, struct v4l2_buffer *buffer, int nonblocking, sleep_lock_t *lock);
int  video_queue_export(video_queue_t *queue, struct v4l2_exportbuffer *export);
int  video_queue_stream_on(video_queue_t *queue);
/* Every buffer back to the application's side, as after STREAMOFF; the driver has stopped filling. error: the device is gone. */
void video_queue_stream_off(video_queue_t *queue, uint8_t error);
/* Drops the queue's buffer references: mappings and exported fds keep their memory (Linux orphaned buffers). */
void video_queue_free(video_queue_t *queue);
/* Without the device lock. */
int  video_queue_poll(video_queue_t *queue, poll_table_t *table);
vnode_t *video_queue_map(video_queue_t *queue, uint64_t *offset, int *error);

/* Driver side, from transfer callbacks: never sleeps. A frame begins (counted even when dropped) with the next queued buffer or NULL. */
video_buffer_t *video_queue_frame_begin(video_queue_t *queue);
void video_queue_buffer_done(video_queue_t *queue, video_buffer_t *buffer);
/* The transfers failed for good: waiters return EIO. */
void video_queue_fail(video_queue_t *queue);
/* Copies at the buffer's fill level; a frame larger than the buffer is cut and marked as an error. */
void video_buffer_append(video_buffer_t *buffer, const uint8_t *data, uint32_t length);
