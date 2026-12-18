/* DRM stress on 4 CPUs (glibc -static, make test step 10): thread races, then a 512 MiB texture on fragmented memory. */
#include <fcntl.h>
#include <stdlib.h>
#include <sys/sysinfo.h>
#include "common/drm_thread_stress.h"

#define DRM_STRESS_ROUNDS        100
#define FRAGMENT_SIDE            128                       /* 128x128x4 = 64 KiB = one 16-page buddy block */
#define FRAGMENTS_PER_FILE       8192                      /* 512 MiB, inside the per-file memory limit */
#define FRAGMENT_FILES_MAX       8
#define FRAGMENT_HEADROOM_BYTES  (96ULL << 20)             /* left free for the kernel; far below 512 MiB */
#define FRAGMENT_CHECK_INTERVAL  256
#define TEXTURE_WIDTH            8192
#define TEXTURE_HEIGHT           16384                     /* 8192x16384x4 = 512 MiB */
#define TEXTURE_BYTES            ((uint64_t)TEXTURE_WIDTH * TEXTURE_HEIGHT * 4)

typedef struct {
    int cards[FRAGMENT_FILES_MAX];
    uint32_t *handles[FRAGMENT_FILES_MAX];
    uint32_t counts[FRAGMENT_FILES_MAX];
} fragments_t;

static int dumb_create(int card, uint32_t width, uint32_t height, struct drm_mode_create_dumb *create) {
    *create = (struct drm_mode_create_dumb){ .width = width, .height = height, .bpp = DRM_STRESS_DUMB_BITS };
    return ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, create);
}

static void dumb_destroy(int card, uint32_t handle) {
    struct drm_mode_destroy_dumb destroy = { .handle = handle };
    ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
}

static uint64_t free_bytes(void) {
    struct sysinfo information;
    sysinfo(&information);
    return (uint64_t)information.freeram * information.mem_unit;
}

/* Kernel bookkeeping per buffer also uses memory, so the fill stops on measured free RAM, checked every batch. */
static int memory_left(uint64_t created) {
    return created % FRAGMENT_CHECK_INTERVAL || free_bytes() > FRAGMENT_HEADROOM_BYTES;
}

/* Fills free memory with 64 KiB buffers, then frees every other one: the free memory is mostly 16-page holes. */
static uint64_t memory_fragment(fragments_t *fragments) {
    uint64_t created = 0;
    int full = 0;
    for (int file = 0; file < FRAGMENT_FILES_MAX && !full; file++) {
        fragments->cards[file] = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        fragments->handles[file] = malloc(FRAGMENTS_PER_FILE * sizeof(uint32_t));
        if (fragments->cards[file] < 0 || !fragments->handles[file]) break;
        struct drm_mode_create_dumb create;
        while (fragments->counts[file] < FRAGMENTS_PER_FILE && !(full = !memory_left(created))) {
            if (dumb_create(fragments->cards[file], FRAGMENT_SIDE, FRAGMENT_SIDE, &create) != 0) { full = 1; break; }
            fragments->handles[file][fragments->counts[file]++] = create.handle;
            created++;
        }
    }
    for (int file = 0; file < FRAGMENT_FILES_MAX; file++)
        for (uint32_t index = 0; index < fragments->counts[file]; index += 2) dumb_destroy(fragments->cards[file], fragments->handles[file][index]);
    return created;
}

static void fragments_release(fragments_t *fragments) {
    for (int file = 0; file < FRAGMENT_FILES_MAX; file++) {
        if (fragments->cards[file] > 0) close(fragments->cards[file]);
        free(fragments->handles[file]);
    }
}

static char *texture_map(int card, uint32_t handle) {
    struct drm_mode_map_dumb map = { .handle = handle };
    if (ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) return MAP_FAILED;
    return mmap(NULL, TEXTURE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, card, (off_t)map.offset);
}

/* Writes the first, middle and last page through one mapping and reads them back through a second one. */
static int texture_use(int card, uint32_t handle) {
    static const uint64_t offsets[] = { 0, TEXTURE_BYTES / 2, TEXTURE_BYTES - DRM_STRESS_PAGE_SIZE };
    char *pixels = texture_map(card, handle);
    if (pixels == MAP_FAILED) return 0;
    for (int index = 0; index < 3; index++) pixels[offsets[index]] = (char)(0x5A + index);
    munmap(pixels, TEXTURE_BYTES);
    pixels = texture_map(card, handle);
    if (pixels == MAP_FAILED) return 0;
    int matches = 1;
    for (int index = 0; index < 3; index++) matches &= pixels[offsets[index]] == (char)(0x5A + index);
    munmap(pixels, TEXTURE_BYTES);
    return matches;
}

/* REV-23: a big texture needs no contiguous memory, its pages come in scatter-gather runs. */
static int fragmented_texture_check(int card) {
    fragments_t fragments = { 0 };
    uint64_t created = memory_fragment(&fragments);
    struct drm_mode_create_dumb texture;
    int created_texture = created * (FRAGMENT_SIDE * FRAGMENT_SIDE * 4) / 2 > TEXTURE_BYTES &&
                          dumb_create(card, TEXTURE_WIDTH, TEXTURE_HEIGHT, &texture) == 0;
    int used = created_texture && texture_use(card, texture.handle);
    if (created_texture) dumb_destroy(card, texture.handle);
    fragments_release(&fragments);
    printf("OCARINA-DRM-FRAGMENTED-%s %llu 64 KiB buffers, every other one freed, 512 MiB texture %s\n",
           used ? "OK" : "FAIL", (unsigned long long)created,
           used ? "allocated, written and read back" : created_texture ? "not usable" : "not allocated");
    return used;
}

int main(void) {
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (card < 0) {
        printf("OCARINA-DRM-STRESS-FAIL no /dev/dri/card0\n");
        return 1;
    }
    int failures = drm_thread_stress(card, DRM_STRESS_ROUNDS);
    printf("OCARINA-DRM-STRESS-%s %d threads, %d rounds, %d failed checks\n", failures ? "FAIL" : "OK",
           DRM_STRESS_THREADS, DRM_STRESS_ROUNDS, failures);
    fflush(stdout);
    int texture_ok = fragmented_texture_check(card);
    fflush(stdout);
    close(card);
    return failures != 0 || !texture_ok;
}
