/* kernel/block/queue/request_queue.c — per-disk request queues: tags, bounce buffers, completion waits and timeouts (see docs/drivers/storage.md, "Request queues"). */
#include "request_queue.h"
#include "lib/bit_count.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"

#define BLOCK_PAGE_SIZE               4096u
#define BLOCK_BOUNCE_PAGES_MAXIMUM    16u     /* 64 KiB per request */
#define BLOCK_BOUNCE_KEPT_TAGS        4u      /* only the low tags keep their bounce buffer between requests */
#define BLOCK_REQUESTS_PER_CALL       4u      /* chunks one read or write keeps in flight */
#define BLOCK_NO_TAG                  0xFFFFFFFFu
#define BLOCK_INTERRUPT_RECHECK_TICKS (SYSTEM_TIMER_TICKS_PER_SECOND / 10)
#define BLOCK_IN_FLIGHT_LOG_MINIMUM   2u

/* Matches wait_queue_wait_timeout's monotonic clock even when the last timer interrupt was delayed. */
static uint64_t block_monotonic_tick(void) { return system_timer_nanoseconds() / SYSTEM_TIMER_NANOSECONDS_PER_TICK; }

int block_command_wait(wait_queue_t *queue, int (*condition)(void *context), void *context, int polled) {
    uint64_t now = block_monotonic_tick();
    uint64_t deadline = now + BLOCK_COMMAND_TIMEOUT_TICKS;
    uint64_t interval = polled ? 1 : BLOCK_INTERRUPT_RECHECK_TICKS;
    while (!condition(context)) {
        now = block_monotonic_tick();
        if (now >= deadline) return condition(context);
        uint64_t wake = now + interval;
        wait_queue_wait_timeout(queue, condition, context, wake < deadline ? wake : deadline);
    }
    return 1;
}

static uint32_t block_all_tags(uint32_t depth) { return depth >= 32 ? 0xFFFFFFFFu : (1u << depth) - 1; }

block_request_queue_t *block_queue_create(const block_device_t *disk) {
    block_request_queue_t *queue = kmalloc(sizeof(*queue));
    if (!queue) return NULL;
    memory_set(queue, 0, sizeof(*queue));
    uint32_t depth = disk->queue_depth ? disk->queue_depth : 1;
    queue->depth = depth < BLOCK_QUEUE_DEPTH_MAXIMUM ? depth : BLOCK_QUEUE_DEPTH_MAXIMUM;
    queue->free_tags = block_all_tags(queue->depth);
    queue->injected_timeouts = disk->injected_timeouts;
    queue->timeout_ticks = BLOCK_COMMAND_TIMEOUT_TICKS;
    queue->tag_wait_queue = (wait_queue_t)WAIT_QUEUE_INITIALIZER;
    queue->references = 1;
    return queue;
}

static void block_bounce_release(block_request_t *request) {
    if (request->bounce.physical_address) dma_free(request->bounce.physical_address, request->bounce_pages);
    request->bounce = (dma_buffer_t){ 0 };
    request->bounce_pages = 0;
}

/* The disk's reference goes at its release; a completion in progress holds its own, so it never wakes freed memory. */
void block_queue_release(block_request_queue_t *queue) {
    if (!queue || __atomic_sub_fetch(&queue->references, 1, __ATOMIC_ACQ_REL) != 0) return;
    for (uint32_t tag = 0; tag < BLOCK_QUEUE_DEPTH_MAXIMUM; tag++) {
        if (!queue->requests[tag]) continue;
        block_bounce_release(queue->requests[tag]);
        kfree(queue->requests[tag]);
    }
    kfree(queue);
}

typedef struct {
    block_request_queue_t *queue;
    uint32_t               tag;
    uint8_t                ignore_stop;
} block_tag_wait_t;

/* Takes the lowest free tag with one compare-and-swap; also the wait condition, so it runs under the wait-queue lock. */
static int block_tag_take(void *context) {
    block_tag_wait_t *wait = context;
    block_request_queue_t *queue = wait->queue;
    if (queue->dead) return 1;
    if (queue->stop_count && !wait->ignore_stop) return 0;
    uint32_t free_tags = __atomic_load_n(&queue->free_tags, __ATOMIC_ACQUIRE);
    while (free_tags) {
        uint32_t tag = (uint32_t)__builtin_ctz(free_tags);
        if (__atomic_compare_exchange_n(&queue->free_tags, &free_tags, free_tags & ~(1u << tag), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            wait->tag = tag;
            return 1;
        }
    }
    return 0;
}

static void block_tag_free(block_request_queue_t *queue, uint32_t tag) {
    __atomic_or_fetch(&queue->free_tags, 1u << tag, __ATOMIC_RELEASE);
    wait_queue_wake_all(&queue->tag_wait_queue);
}

static int block_queue_idle(void *context) {
    block_request_queue_t *queue = context;
    return queue->free_tags == block_all_tags(queue->depth);
}

void block_queue_stop(block_request_queue_t *queue) { __atomic_add_fetch(&queue->stop_count, 1, __ATOMIC_SEQ_CST); }

void block_queue_start(block_request_queue_t *queue) {
    uint32_t count = __atomic_load_n(&queue->stop_count, __ATOMIC_SEQ_CST);
    while (count && !__atomic_compare_exchange_n(&queue->stop_count, &count, count - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    wait_queue_wake_all(&queue->tag_wait_queue);
}

void block_queue_drain(block_request_queue_t *queue) { wait_queue_wait(&queue->tag_wait_queue, block_queue_idle, queue); }

void block_queue_kill(block_request_queue_t *queue) {
    __atomic_store_n(&queue->dead, 1, __ATOMIC_SEQ_CST);
    wait_queue_wake_all(&queue->tag_wait_queue);
    block_queue_drain(queue);
}

/* Grow-only, so a tag that served a large transfer serves smaller ones without a new allocation. */
static int block_bounce_reserve(block_request_t *request, uint32_t pages) {
    if (pages <= request->bounce_pages) return 1;
    block_bounce_release(request);
    if (!dma_allocate(pages, DMA_LIMIT_32_BIT, &request->bounce)) return 0;
    request->bounce_pages = pages;
    return 1;
}

static block_request_t *block_request_slot(block_request_queue_t *queue, uint32_t tag) {
    if (!queue->requests[tag]) {
        block_request_t *request = kmalloc(sizeof(*request));
        if (!request) return NULL;
        memory_set(request, 0, sizeof(*request));
        request->queue = queue;
        request->completion_wait_queue = (wait_queue_t)WAIT_QUEUE_INITIALIZER;
        queue->requests[tag] = request;
    }
    return queue->requests[tag];
}

/* Logs each new power of two of requests in flight at once, the evidence that the disk really runs them together. */
static void block_in_flight_note(const block_device_t *disk, block_request_queue_t *queue) {
    uint32_t in_flight = bit_count(~__atomic_load_n(&queue->free_tags, __ATOMIC_RELAXED) & block_all_tags(queue->depth));
    uint32_t logged = __atomic_load_n(&queue->in_flight_logged, __ATOMIC_RELAXED);
    if (in_flight < BLOCK_IN_FLIGHT_LOG_MINIMUM || in_flight & (in_flight - 1) || in_flight <= logged) return;
    if (!__atomic_compare_exchange_n(&queue->in_flight_logged, &logged, in_flight, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    serial_puts("[block] ");
    serial_puts(disk->name);
    serial_puts(": ");
    serial_put_decimal(in_flight);
    serial_puts(" requests in flight\n");
}

/* A read or write takes one of the injected timeouts; the driver then leaves the command unannounced. */
static uint8_t block_fault_take(block_request_queue_t *queue, block_operation_t operation) {
    if (operation != BLOCK_OPERATION_READ && operation != BLOCK_OPERATION_WRITE) return 0;
    uint32_t left = __atomic_load_n(&queue->injected_timeouts, __ATOMIC_ACQUIRE);
    while (left)
        if (__atomic_compare_exchange_n(&queue->injected_timeouts, &left, left - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}

static void block_request_prepare(block_device_t *disk, block_request_t *request, const block_command_t *command) {
    uint32_t hardware_queues = disk->hardware_queue_count ? disk->hardware_queue_count : 1;
    request->operation = command->operation;
    request->first_sector = command->first_sector;
    request->sector_count = command->sector_count;
    request->buffer_physical_address = request->bounce.physical_address;
    request->hardware_queue = sched_current_cpu() % hardware_queues;
    request->attempts = 0;
    request->driver_generation = 0;
    request->fault_injected = disk->timeout ? block_fault_take(disk->queue, command->operation) : 0;
    request->status = 0;
    request->completed = 0;
    request->caller_buffer = command->data;
}

/* Takes a tag (sleeping for one only when may_wait), fills the request and hands it to the driver; NULL when the queue is dead or full. */
static block_request_t *block_request_start(block_device_t *disk, const block_command_t *command, int may_wait) {
    block_request_queue_t *queue = disk->queue;
    block_tag_wait_t wait = { queue, BLOCK_NO_TAG, command->ignore_stop };
    if (may_wait) wait_queue_wait(&queue->tag_wait_queue, block_tag_take, &wait);
    else if (!queue->stop_count || command->ignore_stop) block_tag_take(&wait);
    if (wait.tag == BLOCK_NO_TAG) return NULL;
    uint64_t bytes = command->data ? command->sector_count * disk->sector_size : 0;
    block_request_t *request = block_request_slot(queue, wait.tag);
    uint32_t pages = (uint32_t)((bytes + BLOCK_PAGE_SIZE - 1) / BLOCK_PAGE_SIZE);
    if (!request || queue->dead || !disk->submit || (pages && !block_bounce_reserve(request, pages))) {
        block_tag_free(queue, wait.tag);
        return NULL;
    }
    request->tag = wait.tag;
    block_request_prepare(disk, request, command);
    if (command->operation == BLOCK_OPERATION_WRITE) memory_copy(request->bounce.virtual_address, command->data, bytes);
    block_in_flight_note(disk, queue);
    disk->submit(disk, request);
    return request;
}

/* The waiter may free the tag once it sees completed, so a queue reference keeps the request's memory until the wake is done. */
void block_request_complete(block_request_t *request, int status) {
    block_request_queue_t *queue = request->queue;
    __atomic_add_fetch(&queue->references, 1, __ATOMIC_RELAXED);
    request->status = status;
    __atomic_store_n(&request->completed, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&request->completion_wait_queue);
    block_queue_release(queue);
}

int block_request_completed(const block_request_t *request) { return __atomic_load_n(&request->completed, __ATOMIC_ACQUIRE) != 0; }

static int block_request_done(void *context) { return block_request_completed(context); }

/* Sleeps until the driver completes the request; past the deadline the driver polls, then recovers (Linux blk_mq_rq_timed_out). */
static void block_request_wait(block_device_t *disk, block_request_t *request) {
    uint64_t deadline = block_monotonic_tick() + disk->queue->timeout_ticks;
    while (!block_request_completed(request)) {
        uint64_t now = block_monotonic_tick();
        uint64_t recheck = now + (disk->polled ? 1 : BLOCK_INTERRUPT_RECHECK_TICKS);
        if (wait_queue_wait_timeout(&request->completion_wait_queue, block_request_done, request, recheck < deadline ? recheck : deadline))
            return;
        if (disk->poll) disk->poll(disk);
        if (block_request_completed(request) || block_monotonic_tick() < deadline) continue;
        disk->timeout(disk, request);
        deadline = block_monotonic_tick() + disk->queue->timeout_ticks;
    }
}

/* Copies a read out, gives the tag back and returns 0 or -1; a stuck device keeps the bounce buffer for good. */
static int block_request_finish(block_device_t *disk, block_request_t *request) {
    int status = request->status;
    if (status == 0 && request->operation == BLOCK_OPERATION_READ)
        memory_copy(request->caller_buffer, request->bounce.virtual_address, request->sector_count * disk->sector_size);
    if (status == BLOCK_TRANSFER_DEVICE_STUCK) {
        request->bounce = (dma_buffer_t){ 0 };
        request->bounce_pages = 0;
    } else if (request->tag >= BLOCK_BOUNCE_KEPT_TAGS) {
        block_bounce_release(request);
    }
    block_tag_free(disk->queue, request->tag);
    return status == 0 ? 0 : -1;
}

int block_queue_execute(block_device_t *disk, const block_command_t *command) {
    block_request_t *request = block_request_start(disk, command, 1);
    if (!request) return -1;
    block_request_wait(disk, request);
    return block_request_finish(disk, request);
}

static uint32_t block_chunk_limit(const block_device_t *disk) {
    uint32_t limit = BLOCK_BOUNCE_PAGES_MAXIMUM * BLOCK_PAGE_SIZE / disk->sector_size;
    return disk->maximum_sectors_per_transfer && disk->maximum_sectors_per_transfer < limit ? disk->maximum_sectors_per_transfer : limit;
}

/* A window of requests: more start while tags are free, the oldest is waited for; only an empty window sleeps for a tag, so no thread holds tags while waiting for more. */
int block_queue_transfer(block_device_t *disk, const block_command_t *command) {
    block_request_t *window[BLOCK_REQUESTS_PER_CALL];
    uint32_t oldest = 0, in_flight = 0, chunk_limit = block_chunk_limit(disk);
    block_command_t part = *command;
    uint64_t remaining = command->sector_count;
    int result = 0;
    while (remaining || in_flight) {
        if (remaining && in_flight < BLOCK_REQUESTS_PER_CALL) {
            part.sector_count = remaining < chunk_limit ? remaining : chunk_limit;
            block_request_t *request = block_request_start(disk, &part, in_flight == 0);
            if (request) {
                window[(oldest + in_flight++) % BLOCK_REQUESTS_PER_CALL] = request;
                part.first_sector += part.sector_count;
                part.data += part.sector_count * disk->sector_size;
                remaining -= part.sector_count;
                continue;
            }
            if (!in_flight) return -1;
        }
        block_request_t *request = window[oldest];
        oldest = (oldest + 1) % BLOCK_REQUESTS_PER_CALL;
        in_flight--;
        block_request_wait(disk, request);
        if (block_request_finish(disk, request) != 0) { result = -1; remaining = 0; }
    }
    return result;
}
