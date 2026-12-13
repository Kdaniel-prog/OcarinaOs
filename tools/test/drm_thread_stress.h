/* DRM thread stress shared by the step-9 leak test and the step-10 SMP test: threads race on one DRM file (REV-4, B5). */
#pragma once
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define DRM_STRESS_THREADS      4
#define DRM_STRESS_PAGE_SIZE    4096
#define DRM_STRESS_DUMB_SIDE    64
#define DRM_STRESS_DUMB_BITS    32

static pthread_barrier_t drm_stress_barrier;
static int drm_stress_card;
static int drm_stress_rounds;
static int drm_stress_failures;
static uint32_t drm_stress_contested_handle;
static uint64_t drm_stress_contested_offset;
static int drm_stress_contested_closes;

static void drm_stress_check(int condition, const char *what) {
    if (condition) return;
    if (__atomic_fetch_add(&drm_stress_failures, 1, __ATOMIC_RELAXED) < 10) printf("[drm-stress] failed: %s\n", what);
}

static void drm_stress_contested_close(void) {
    struct drm_gem_close request = { .handle = drm_stress_contested_handle };
    if (ioctl(drm_stress_card, DRM_IOCTL_GEM_CLOSE, &request) == 0)
        __atomic_fetch_add(&drm_stress_contested_closes, 1, __ATOMIC_RELAXED);
    else
        drm_stress_check(errno == EINVAL, "racing GEM_CLOSE fails with EINVAL");
}

/* The mapping may win (and keeps the object alive until munmap) or lose with EINVAL or EACCES, never anything else. */
static void drm_stress_contested_map(void) {
    char *pixels = mmap(NULL, DRM_STRESS_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, drm_stress_card,
                        (off_t)drm_stress_contested_offset);
    if (pixels == MAP_FAILED) {
        drm_stress_check(errno == EINVAL || errno == EACCES, "mmap racing a close fails with EINVAL or EACCES");
        return;
    }
    pixels[0] = 1;
    munmap(pixels, DRM_STRESS_PAGE_SIZE);
}

/* One thread's own buffer: create, map, export, close the dma-buf, destroy, while the other threads do the same. */
static void drm_stress_own_buffer(void) {
    struct drm_mode_create_dumb create = { .width = DRM_STRESS_DUMB_SIDE, .height = DRM_STRESS_DUMB_SIDE, .bpp = DRM_STRESS_DUMB_BITS };
    if (ioctl(drm_stress_card, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) { drm_stress_check(0, "CREATE_DUMB"); return; }
    struct drm_mode_map_dumb map = { .handle = create.handle };
    char *pixels = ioctl(drm_stress_card, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0
        ? mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_stress_card, (off_t)map.offset) : MAP_FAILED;
    drm_stress_check(pixels != MAP_FAILED, "MAP_DUMB + mmap");
    if (pixels != MAP_FAILED) { pixels[0] = 1; munmap(pixels, create.size); }
    struct drm_prime_handle prime = { .handle = create.handle, .flags = DRM_CLOEXEC | DRM_RDWR };
    drm_stress_check(ioctl(drm_stress_card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0 && close(prime.fd) == 0, "PRIME export");
    struct drm_mode_destroy_dumb destroy = { .handle = create.handle };
    drm_stress_check(ioctl(drm_stress_card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0, "DESTROY_DUMB");
}

/* Even threads close the contested handle while odd ones map it; own buffers come after, as they reuse freed handles. */
static void *drm_stress_thread(void *argument) {
    long index = (long)argument;
    for (int round = 0; round < drm_stress_rounds; round++) {
        pthread_barrier_wait(&drm_stress_barrier);
        if (index % 2) drm_stress_contested_map(); else drm_stress_contested_close();
        pthread_barrier_wait(&drm_stress_barrier);
        drm_stress_own_buffer();
        pthread_barrier_wait(&drm_stress_barrier);
    }
    return NULL;
}

static void drm_stress_round_prepare(void) {
    struct drm_mode_create_dumb create = { .width = DRM_STRESS_DUMB_SIDE, .height = DRM_STRESS_DUMB_SIDE, .bpp = DRM_STRESS_DUMB_BITS };
    drm_stress_check(ioctl(drm_stress_card, DRM_IOCTL_MODE_CREATE_DUMB, &create) == 0, "CREATE_DUMB (contested)");
    struct drm_mode_map_dumb map = { .handle = create.handle };
    drm_stress_check(ioctl(drm_stress_card, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0, "MAP_DUMB (contested)");
    drm_stress_contested_handle = create.handle;
    drm_stress_contested_offset = map.offset;
}

/* Returns the number of failed checks; exactly one of each round's racing GEM_CLOSE calls must succeed. */
static int drm_thread_stress(int card, int rounds) {
    pthread_t threads[DRM_STRESS_THREADS];
    drm_stress_card = card;
    drm_stress_rounds = rounds;
    drm_stress_failures = 0;
    drm_stress_contested_closes = 0;
    pthread_barrier_init(&drm_stress_barrier, NULL, DRM_STRESS_THREADS + 1);
    for (long index = 0; index < DRM_STRESS_THREADS; index++)
        drm_stress_check(pthread_create(&threads[index], NULL, drm_stress_thread, (void *)index) == 0, "pthread_create");
    for (int round = 0; round < rounds; round++) {
        drm_stress_round_prepare();
        pthread_barrier_wait(&drm_stress_barrier);
        pthread_barrier_wait(&drm_stress_barrier);
        pthread_barrier_wait(&drm_stress_barrier);
        drm_stress_check(drm_stress_contested_closes == round + 1, "exactly one racing GEM_CLOSE succeeds");
    }
    for (int index = 0; index < DRM_STRESS_THREADS; index++) pthread_join(threads[index], NULL);
    pthread_barrier_destroy(&drm_stress_barrier);
    return drm_stress_failures;
}
