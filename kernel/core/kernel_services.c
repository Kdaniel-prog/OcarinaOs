/* kernel/core/kernel_services.c — kernel threads and the deferred-work service thread (see docs/drivers/platform.md, "Kernel services thread"). */
#include "kernel_services.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/linux/task.h"
#include "../../kernel/linux/cgroup.h"
#include "../../kernel/wayland/wayland.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/heap.h"
#include "platform/serial.h"
#include "log.h"
#include "audio/sound_card.h"
#include "platform/thermal.h"

static volatile uint32_t pending_services = 0;
static wait_queue_t services_wait_queue = WAIT_QUEUE_INITIALIZER;

thread_t *kernel_thread_start(void (*entry)(void)) {
    process_t *process = process_create(PERSONALITY_KERNEL);
    if (!process) return NULL;
    thread_t *thread = thread_create(process, entry);
    if (thread) sched_add_thread(thread);
    return thread;
}

void kernel_services_request(uint32_t services) {
    __atomic_or_fetch(&pending_services, services, __ATOMIC_SEQ_CST);
    wait_queue_wake_all(&services_wait_queue);
}

static int services_pending(void *context) {
    (void)context;
    return pending_services != 0;
}

/* NT and Mach processes are single-threaded: once the last one is freed, nothing may stay charged to them (SEC-4). */
static void report_foreign_teardown(void) {
    uint64_t left = pmm_tag_pages(MEMORY_TAG_WINDOWS) + pmm_tag_pages(MEMORY_TAG_MACOS) +
                    heap_tag_bytes(MEMORY_TAG_WINDOWS) + heap_tag_bytes(MEMORY_TAG_MACOS);
    if (!left) serial_puts("OCARINA-FOREIGN-TEARDOWN-OK\n");
}

/* The reaper: runs under the kernel lock, after each thread's last switch away (docs/scheduler.md, "Thread teardown"). */
static void release_finished_threads(void) {
    thread_t *thread = sched_take_finished_threads();
    while (thread) {
        thread_t *following = thread->finished_next;
        personality_t personality = thread->process->personality;
        if (personality == PERSONALITY_LINUX) linux_thread_release(thread);
        else thread_release_finished(thread);
        if (personality == PERSONALITY_WINDOWS || personality == PERSONALITY_MACOS) report_foreign_teardown();
        thread = following;
    }
}

static void request_reap(void) {
    kernel_services_request(KERNEL_SERVICE_REAP);
}

/* Interrupt handlers cannot touch Linux wait queues, so they hand the wake-up to this thread. */
static void kernel_services_thread(void) {
    for (;;) {
        wait_queue_wait(&services_wait_queue, services_pending, NULL);
        uint32_t services = __atomic_exchange_n(&pending_services, 0, __ATOMIC_SEQ_CST);
        if (services & KERNEL_SERVICE_REAP) release_finished_threads();
        if (services & KERNEL_SERVICE_THERMAL) thermal_poll();
        if (services & KERNEL_SERVICE_CGROUP) cgroup_memory_dying_release();
        if (services & KERNEL_SERVICE_SOUND) sound_service();
        if (services & KERNEL_SERVICE_IO_NOTIFY) linux_wait_run_deferred();
        if (services & KERNEL_SERVICE_LOG_SCREEN) log_screen_flush();
        wayland_tick();
    }
}

void kernel_services_start(void) {
    sched_set_thread_finished_hook(request_reap);
    kernel_services_request(KERNEL_SERVICE_REAP);   // threads that finished during boot
    kernel_thread_start(kernel_services_thread);
}
