/* tools/fuzz/host_kernel.c — the other kernel services the block layer and the filesystems call, on the host (docs/testing.md, "Fuzzing"). */
#include "core/kernel_services.h"
#include "compatibility/linux/process/task.h"
#include "sched/sched.h"
#include "vfs/cache/page_cache.h"
#include "vfs/pseudo_filesystems/procfs/procfs.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "block/block.h"
#include "device/device.h"

void wait_queue_wait(wait_queue_t *queue, int (*condition)(void *context), void *context) {
    (void)queue;
    condition(context);
}

void wait_queue_wake_all(wait_queue_t *queue) { (void)queue; }

int64_t linux_realtime_seconds(void) { return 0; }

void page_cache_invalidate(vnode_t *vnode, uint64_t offset, uint64_t length) { (void)vnode; (void)offset; (void)length; }

void serial_puts(const char *text) { (void)text; }
void serial_putc(char character) { (void)character; }
void serial_put_decimal(uint64_t value) { (void)value; }
void serial_put_hex(uint64_t value, int digit_count) { (void)value; (void)digit_count; }

uint64_t page_cache_read_page(vnode_t *vnode, uint64_t page_index) { (void)vnode; (void)page_index; return 0; }

uint64_t string_length(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    return length;
}

volatile uint64_t tick_count;

/* One thread on the host: a sleeping lock is always free, so its waits and hand-offs only check the condition. */
void wait_queue_wait_exclusive(wait_queue_t *queue, int (*condition)(void *context), void *context) {
    (void)queue;
    condition(context);
}

int wait_queue_wait_timeout(wait_queue_t *queue, int (*condition)(void *context), void *context, uint64_t deadline_tick) {
    (void)queue;
    (void)deadline_tick;
    return condition(context);
}

void wait_queue_hand_off(wait_queue_t *queue, void (*no_waiter)(void *context), void *context) {
    (void)queue;
    no_waiter(context);
}

uint64_t page_cache_shared_page(vnode_t *vnode, uint64_t page_index) { (void)vnode; (void)page_index; return 0; }

void vnode_retain(vnode_t *vnode) { vnode->reference_count++; }

void vnode_release(vnode_t *vnode) {
    if (!vnode || --vnode->reference_count || !vnode->ops || !vnode->ops->release) return;
    vnode->flags |= VNODE_FLAG_RELEASE_PENDING;
    vnode->ops->release(vnode);
}

int vnode_release_finish(vnode_t *vnode) {
    vnode->flags &= (uint16_t)~VNODE_FLAG_RELEASE_PENDING;
    return vnode->reference_count == 0;
}

/* No threads on the host: ext4 commits only when the fuzzed mount itself commits. */
struct thread *kernel_thread_start(void (*entry)(void)) { (void)entry; return NULL; }

void sched_sleep_until(uint64_t deadline_tick) { (void)deadline_tick; }

vnode_t *procfs_create_file(const char *directory, const char *name, vnode_ops_t *ops, void *private_data) {
    (void)directory;
    (void)name;
    (void)ops;
    (void)private_data;
    return NULL;
}

/* No driver model on the host: block devices get no /sys entries and no references beyond their own. */
void device_retain(device_t *device) { (void)device; }
void device_release(device_t *device) { (void)device; }
void block_device_model_add(block_device_t *device) { (void)device; }
void block_device_model_remove(block_device_t *device) { (void)device; }

/* One CPU and a clock that stands still: the memory disk completes every request before its submit returns. */
uint32_t sched_current_cpu(void) { return 0; }
uint64_t system_timer_nanoseconds(void) { return 0; }

void procfs_remove(const char *directory, const char *name) { (void)directory; (void)name; }
