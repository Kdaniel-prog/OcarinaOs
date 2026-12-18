/* kernel/compatibility/linux/vdso/vdso.c — the vDSO image and its clock page (Linux vvar); see docs/kernel/linux-abi.md ("vDSO"). */
#include "vdso.h"
#include "vdso_data.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/cpu/cpuid.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/time/system_timer.h"
#include "lib/memory.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"

#define CPUID_EXTENDED_FEATURES 0x80000001
#define CPUID_EDX_RDTSCP        (1u << 27)

extern const uint8_t vdso_image_start[], vdso_image_end[];

static vdso_data_t *data;          /* the clock page; the image pages follow it */
static uint64_t     data_physical;
static uint64_t     image_pages;
static spinlock_t   write_lock = SPINLOCK_INITIALIZER;

/* Linux vdso_write_begin: an odd sequence makes readers wait; the fence keeps it before the stores. */
static uint64_t write_begin(void) {
    uint64_t flags = spinlock_acquire_save(&write_lock);
    __atomic_store_n(&data->sequence, data->sequence + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return flags;
}

static void write_end(uint64_t flags) {
    __atomic_store_n(&data->sequence, data->sequence + 1, __ATOMIC_RELEASE);
    spinlock_release_restore(&write_lock, flags);
}

void vdso_initialize(void) {
    uint64_t image_bytes = (uint64_t)(vdso_image_end - vdso_image_start);
    image_pages = (image_bytes + VMM_PAGE_SIZE - 1) / VMM_PAGE_SIZE;
    uint8_t *pages = pmm_alloc_contiguous(1 + image_pages);
    if (!pages) return;   /* no vDSO: the C library makes the system calls */
    data_physical = (uint64_t)pages;
    uint8_t *mapped = phys_to_virt(data_physical);
    memory_set(mapped, 0, (1 + image_pages) * VMM_PAGE_SIZE);
    memory_copy(mapped + VMM_PAGE_SIZE, vdso_image_start, image_bytes);
    data = (vdso_data_t *)mapped;
    vdso_clock_publish();
    data->processor_id_in_tsc_aux = cpuid_maximum_leaf(CPUID_EXTENDED_FEATURES) >= CPUID_EXTENDED_FEATURES &&
                                    (cpuid_query(CPUID_EXTENDED_FEATURES, 0).edx & CPUID_EDX_RDTSCP);
}

void vdso_clock_publish(void) {
    if (!data) return;
    system_timer_tsc_t tsc;
    uint64_t flags = write_begin();
    data->tsc_clock = system_timer_tsc_parameters(&tsc);
    if (data->tsc_clock) {
        data->tsc_at_base = tsc.tsc_at_base;
        data->nanoseconds_at_base = tsc.nanoseconds_at_base;
        data->tsc_to_nanoseconds = tsc.tsc_to_nanoseconds;
    }
    data->boottime_offset = system_timer_suspended_nanoseconds();
    write_end(flags);
}

void vdso_realtime_publish(const vdso_realtime_t *realtime) {
    if (!data) return;
    uint64_t flags = write_begin();
    data->realtime_linear = (uint32_t)realtime->linear;
    data->realtime_offset = realtime->offset;
    data->realtime_epoch = realtime->epoch;
    data->realtime_rate = realtime->rate;
    data->timezone_minutes_west = realtime->minutes_west;
    data->timezone_daylight_saving = realtime->daylight_saving;
    write_end(flags);
}

/* One device region over both, read-only; the image part then becomes executable (two regions, like [vvar] and [vdso]). */
int64_t vdso_map(address_space_t *space) {
    if (!data) return 0;
    region_request_t request = {
        .length = (1 + image_pages) * VMM_PAGE_SIZE, .protection = PROT_READ, .kind = REGION_DEVICE,
        .write_denied = 1, .device_physical = data_physical,
    };
    int64_t start = address_space_map(space, &request);
    if (start < 0) return start;
    uint64_t image = (uint64_t)start + VMM_PAGE_SIZE;
    int result = address_space_protect(space, image, image_pages * VMM_PAGE_SIZE, PROT_READ | PROT_EXEC);
    if (result < 0) return result;
    space->vdso_image = image;
    return (int64_t)image;
}
