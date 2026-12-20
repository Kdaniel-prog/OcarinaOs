#include "devfs.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "hal/platform/serial.h"
#include "clipboard/clipboard.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/virtual/user_memory.h"
#include "drm/drm.h"
#include "mm/virtual/vmm.h"
#include "mm/physical/pmm.h"
#include "lib/memory.h"
#include "core/log/console.h"
#include "mm/heap/heap.h"
#include "lib/crypto/random.h"
#include "sched/sched.h"
#include "compatibility/linux/process/wait.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/system/log/kmsg.h"
#include "compatibility/linux/synchronization/ntsync/ntsync.h"
#include "compatibility/linux/terminal/pseudoterminal/pseudoterminal.h"
#include "device/device.h"
#include "core/boot_parameters.h"
#include "hal/platform/time/rtc.h"
#include "power/sleep/system_sleep.h"
#include <stdint.h>


/* ── /dev/null ───────────────────────────────────────────────────── */

static int64_t null_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)buf; (void)off; (void)len;
    return 0;   /* EOF immediately */
}

static int64_t null_write(vnode_t *vn, const void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)buf; (void)off;
    return (int64_t)len;   /* silently discard */
}

static vnode_ops_t null_ops = {
    .read  = null_read,
    .write = null_write,
};

/* ── /dev/random, /dev/urandom (Linux 5.18+: both read the same generator, /dev/random waits until it is seeded) ── */
#define MEMORY_DEVICE_MAJOR        1
#define RANDOM_DEVICE_MINOR        8
#define URANDOM_DEVICE_MINOR       9

static int random_device_sleep(uint64_t deadline) {
    sched_block_current(deadline);
    return 0;
}

static int64_t urandom_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    random_bytes(buffer, length);
    return (int64_t)length;
}

static int64_t random_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    while (!random_is_seeded()) random_collect_timer_entropy(random_device_sleep);
    return urandom_read(vnode, buffer, offset, length);
}

/* Written data is mixed in without entropy credit, as on Linux. */
static int64_t random_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    random_add_entropy(buffer, length, 0);
    return (int64_t)length;
}

static vnode_ops_t random_operations  = { .read = random_read,  .write = random_write };
static vnode_ops_t urandom_operations = { .read = urandom_read, .write = random_write };

/* Linux mem devices (drivers/char/mem.c): major 1, /sys/devices/virtual/mem/<name>. */
#define NULL_DEVICE_MINOR          3
#define ZERO_DEVICE_MINOR          5
#define MEMORY_DEVICE_COUNT        4

static const device_class_t memory_class = { .name = "mem" };
static device_t memory_devices[MEMORY_DEVICE_COUNT];
static uint32_t memory_devices_created;

static void memory_device_create(vnode_t *directory, const char *name, vnode_ops_t *operations, uint32_t minor) {
    vnode_t *node = ramfs_create_node(directory, name, VFS_TYPE_CHR, operations, NULL);
    if (!node || memory_devices_created == MEMORY_DEVICE_COUNT) return;
    node->represented_device = vfs_device_encode(MEMORY_DEVICE_MAJOR, minor);
    device_t *device = &memory_devices[memory_devices_created++];
    text_t device_name = TEXT_INITIALIZER(device->name);
    text_append(&device_name, name);
    device->class = &memory_class;
    device->device_number = node->represented_device;
    device_add(device);
}

/* ── /dev/zero ───────────────────────────────────────────────────── */

static int64_t zero_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    uint8_t *p = (uint8_t *)buf;
    for (uint64_t i = 0; i < len; i++) p[i] = 0;
    return (int64_t)len;
}

static vnode_ops_t zero_ops = {
    .read  = zero_read,
    .write = null_write,   /* writes to /dev/zero also discard */
};

/* ── /dev/serial (maps to COM1 — same as fd 1/2) ─────────────────── */

static int64_t serial_vfs_write(vnode_t *vn, const void *buf,
                                 uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    console_write(buf, len);
    return (int64_t)len;
}

static int64_t serial_vfs_read(vnode_t *vn, void *buf,
                                uint64_t off, uint64_t len) {
    (void)vn; (void)buf; (void)off; (void)len;
    return 0;   /* no keyboard driver yet */
}

static vnode_ops_t serial_ops = {
    .read  = serial_vfs_read,
    .write = serial_vfs_write,
};

/* ── /dev/clipboard ──────────────────────────────────────────────── */

static int64_t clipboard_vfs_read(vnode_t *vn, void *buf,
                                   uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    /* Simple non-seekable device: always read from the start */
    return (int64_t)clipboard_read(buf, (int)len);
}

static int64_t clipboard_vfs_write(vnode_t *vn, const void *buf,
                                    uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    return (int64_t)clipboard_write(buf, (int)len);
}

static vnode_ops_t clipboard_ops = {
    .read  = clipboard_vfs_read,
    .write = clipboard_vfs_write,
};

/* ── /dev/fb0 — linear framebuffer device ───────────────────────── *
 *
 * read(off=0, len>=16): returns fb_info_t {width,height,pitch,bpp}
 * read(off>0, len):     returns raw XRGB pixel bytes at that offset
 * write(off, buf, len): writes raw XRGB pixel bytes into framebuffer
 *
 * This is Phase M1a of the modern-OS migration: exposing the display
 * to user-space so a future compositor can draw via open+write.
 * ──────────────────────────────────────────────────────────────── */

typedef struct { uint32_t width, height, pitch, bpp; } fb_info_t;

static int64_t fb0_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn;
    uint8_t  *fb      = fb_get_base();
    uint64_t  w       = fb_get_width();
    uint64_t  h       = fb_get_height();
    uint64_t  pitch   = fb_get_pitch();
    uint64_t  fb_size = h * pitch;

    /* Offset 0: return framebuffer info struct */
    if (off == 0) {
        fb_info_t info = { (uint32_t)w, (uint32_t)h, (uint32_t)pitch, 32 };
        uint64_t  copy = len < sizeof(info) ? len : sizeof(info);
        uint8_t  *dst  = (uint8_t *)buf;
        uint8_t  *src  = (uint8_t *)&info;
        for (uint64_t i = 0; i < copy; i++) dst[i] = src[i];
        return (int64_t)copy;
    }

    /* Other offsets: raw pixel data */
    if (!fb || off >= fb_size) return 0;
    uint64_t avail = fb_size - off;
    if (len > avail) len = avail;
    uint8_t *dst = (uint8_t *)buf;
    uint8_t *src = fb + off;
    for (uint64_t i = 0; i < len; i++) dst[i] = src[i];
    return (int64_t)len;
}

static int64_t fb0_write(vnode_t *vn, const void *buf, uint64_t off, uint64_t len) {
    (void)vn;
    uint8_t  *fb      = fb_get_base();
    uint64_t  fb_size = fb_get_height() * fb_get_pitch();
    if (!fb || off >= fb_size) return 0;
    uint64_t avail = fb_size - off;
    if (len > avail) len = avail;
    const uint8_t *src = (const uint8_t *)buf;
    uint8_t       *dst = fb + off;
    for (uint64_t i = 0; i < len; i++) dst[i] = src[i];
    return (int64_t)len;
}

static uint64_t fb0_mmap_phys(vnode_t *vn, uint64_t offset, uint64_t *size_out) {
    (void)vn;
    uint8_t  *base = fb_get_base();
    uint64_t  size = fb_get_height() * fb_get_pitch();
    if (!base || offset >= size) return 0;
    if (size_out) *size_out = size - offset;
    return virt_to_phys(base) + offset;
}


/* Linux x86-64 fbdev queries. Keep physical and MMIO addresses private. */
#define FBIOGET_VSCREENINFO 0x4600
#define FBIOGET_FSCREENINFO 0x4602
#define FB_VISUAL_TRUECOLOR 2

typedef struct {
    char id[16];
    uint64_t memory_start;
    uint32_t memory_length, type, type_auxiliary, visual;
    uint16_t pan_x, pan_y, wrap_y, padding;
    uint32_t line_length;
    uint64_t mmio_start;
    uint32_t mmio_length, acceleration;
    uint16_t capabilities, reserved[3];
} framebuffer_fixed_t;

typedef struct { uint32_t offset, length, most_significant_bit_right; } framebuffer_channel_t;

typedef struct {
    uint32_t width, height, virtual_width, virtual_height, x_offset, y_offset, bits_per_pixel, grayscale;
    framebuffer_channel_t red, green, blue, transparency;
    uint32_t nonstandard, activate, height_mm, width_mm, acceleration_flags;
    uint32_t timing[8], video_mode, rotation, colorspace, reserved[4];
} framebuffer_variable_t;

_Static_assert(sizeof(framebuffer_fixed_t) == 80, "Linux fb_fix_screeninfo");
_Static_assert(sizeof(framebuffer_variable_t) == 160, "Linux fb_var_screeninfo");

static int64_t fb0_ioctl(vnode_t *node, uint64_t request, uint64_t argument) {
    (void)node;
    if (!fb_get_base()) return -ENODEV;
    if (request == FBIOGET_FSCREENINFO) {
        if (!fb_get_pitch() || fb_get_height() > UINT32_MAX / fb_get_pitch()) return -EOVERFLOW;
        framebuffer_fixed_t fixed = {
            .id = "OcarinaOS", .memory_length = fb_get_height() * fb_get_pitch(),
            .visual = FB_VISUAL_TRUECOLOR, .line_length = fb_get_pitch(),
        };
        return copy_to_user(argument, &fixed, sizeof(fixed));
    }
    if (request == FBIOGET_VSCREENINFO) {
        framebuffer_variable_t variable = {
            .width = fb_get_width(), .height = fb_get_height(),
            .virtual_width = fb_get_width(), .virtual_height = fb_get_height(),
            .bits_per_pixel = 32, .height_mm = UINT32_MAX, .width_mm = UINT32_MAX,
            .red = {16, 8, 0}, .green = {8, 8, 0}, .blue = {0, 8, 0},
        };
        return copy_to_user(argument, &variable, sizeof(variable));
    }
    return -ENOTTY;
}

/* The framebuffer's address and size are fixed at boot, so fb0 needs no lock; like Linux char devices, no position lock. */
static int64_t fb0_file_read(open_file_t *file, void *buffer, uint64_t count) {
    int64_t result = fb0_read(file->vnode, buffer, file->position, count);
    if (result > 0) file->position += (uint64_t)result;
    return result;
}

static int64_t fb0_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    int64_t result = fb0_write(file->vnode, buffer, file->position, count);
    if (result > 0) file->position += (uint64_t)result;
    return result;
}

static int fb0_file_poll(open_file_t *file, poll_table_t *table) {
    (void)file; (void)table;
    return POLLIN | POLLOUT;
}

static int64_t fb0_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    return fb0_ioctl(file->vnode, request, argument);
}

static const file_operations_t fb0_file_operations = {
    .read = fb0_file_read, .write = fb0_file_write, .poll = fb0_file_poll, .ioctl = fb0_file_ioctl,
    .release = vnode_file_release, .lock_free = 1,
};

static int fb0_open(vnode_t *vnode, open_file_t *file) {
    (void)vnode;
    file->operations = &fb0_file_operations;
    return 0;
}

static vnode_ops_t fb0_ops = {
    .open      = fb0_open,
    .mmap_phys = fb0_mmap_phys,
};

/* ── /dev/input/event0 — keyboard event ring buffer (evdev-style) ──
 * /dev/input/event1 — mouse event ring buffer
 *
 * Each read returns zero or more input_event_t records.
 * External code pushes events via devfs_kbd_push() / devfs_mouse_push().
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
    uint64_t time_sec;   /* seconds (currently always 0) */
    uint64_t time_usec;  /* microseconds (currently always 0) */
    uint16_t type;       /* EV_SYN / EV_KEY / EV_REL */
    uint16_t code;       /* key code or axis */
    int32_t  value;      /* 1=press, 0=release, rel amount */
} input_event_t;

#define EV_SYN  0
#define EV_KEY  1
#define EV_REL  2

#define INPUT_RING 128

static volatile input_event_t g_kbd_ring[INPUT_RING];
static volatile uint32_t g_kbd_head = 0, g_kbd_tail = 0;

static volatile input_event_t g_mouse_ring[INPUT_RING];
static volatile uint32_t g_mouse_head = 0, g_mouse_tail = 0;
static linux_wait_queue_t keyboard_queue, mouse_queue;   /* woken through the services thread */

void devfs_kbd_push(uint16_t type, uint16_t code, int32_t value) {
    uint32_t next = (g_kbd_tail + 1) % INPUT_RING;
    if (next == g_kbd_head) return;  /* drop on overflow */
    g_kbd_ring[g_kbd_tail].time_sec  = 0;
    g_kbd_ring[g_kbd_tail].time_usec = 0;
    g_kbd_ring[g_kbd_tail].type      = type;
    g_kbd_ring[g_kbd_tail].code      = code;
    g_kbd_ring[g_kbd_tail].value     = value;
    g_kbd_tail = next;
    if (type == EV_KEY && value) system_sleep_wakeup_event();   // a key press ends s2idle
    linux_wait_queue_wake_deferred(&keyboard_queue, POLLIN);
}

void devfs_mouse_push(uint16_t type, uint16_t code, int32_t value) {
    uint32_t next = (g_mouse_tail + 1) % INPUT_RING;
    if (next == g_mouse_head) return;
    g_mouse_ring[g_mouse_tail].time_sec  = 0;
    g_mouse_ring[g_mouse_tail].time_usec = 0;
    g_mouse_ring[g_mouse_tail].type      = type;
    g_mouse_ring[g_mouse_tail].code      = code;
    g_mouse_ring[g_mouse_tail].value     = value;
    g_mouse_tail = next;
    if (type == EV_KEY && value) system_sleep_wakeup_event();   // a button press, not motion, ends s2idle
    linux_wait_queue_wake_deferred(&mouse_queue, POLLIN);
}

static int64_t evdev_read(volatile input_event_t *ring,
                           volatile uint32_t *head, volatile uint32_t *tail,
                           void *buf, uint64_t len) {
    uint64_t out = 0;
    uint8_t *dst = (uint8_t *)buf;
    while (*head != *tail && out + sizeof(input_event_t) <= len) {
        const uint8_t *src = (const uint8_t *)&ring[*head];
        for (uint64_t i = 0; i < sizeof(input_event_t); i++) dst[out + i] = src[i];
        out   += sizeof(input_event_t);
        *head  = (*head + 1) % INPUT_RING;
    }
    return (int64_t)out;
}

static int64_t event0_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    return evdev_read(g_kbd_ring, &g_kbd_head, &g_kbd_tail, buf, len);
}

static int64_t event1_read(vnode_t *vn, void *buf, uint64_t off, uint64_t len) {
    (void)vn; (void)off;
    return evdev_read(g_mouse_ring, &g_mouse_head, &g_mouse_tail, buf, len);
}

static int event0_poll(vnode_t *vn, int events, poll_table_t *table) {
    (void)vn;
    poll_wait(table, &keyboard_queue);
    if ((events & POLLIN) && g_kbd_head != g_kbd_tail) return POLLIN;
    return 0;
}

static int event1_poll(vnode_t *vn, int events, poll_table_t *table) {
    (void)vn;
    poll_wait(table, &mouse_queue);
    if ((events & POLLIN) && g_mouse_head != g_mouse_tail) return POLLIN;
    return 0;
}

static vnode_ops_t event0_ops = { .read = event0_read, .write = null_write, .poll = event0_poll };
static vnode_ops_t event1_ops = { .read = event1_read, .write = null_write, .poll = event1_poll };

/* ── /dev/shm — named shared memory (Phase M3) ──────────────────── *
 * Compositor calls devfs_shm_create() to allocate contiguous physical
 * pages.  Both compositor and clients mmap the vnode (MAP_SHARED) to
 * get a writable view of the same physical memory.
 * ──────────────────────────────────────────────────────────────────── */

#define SHM_NAME_MAX  64
#define SHM_PAGE_SIZE 4096
#define SHM_DIRECTORY_MODE 01777
#define SHM_MEMORY_SHARE   2   /* at most 1/2 of RAM in all objects together, the tmpfs default */

typedef struct {
    char     name[SHM_NAME_MAX];
    uint64_t phys_base;
    uint64_t size;
} shm_obj_t;

static vnode_t   *g_shm_dir = (void*)0;
static uint64_t   shm_pages_in_use;   /* atomic: creation and the last release run without the kernel lock */

/* Takes page_count pages of the shared-memory budget; 0 when that would pass it. */
static int shm_budget_reserve(uint64_t page_count) {
    uint64_t budget = pmm_total_pages() / SHM_MEMORY_SHARE;
    uint64_t used = __atomic_load_n(&shm_pages_in_use, __ATOMIC_RELAXED);
    do {
        if (used > budget || page_count > budget - used) return 0;
    } while (!__atomic_compare_exchange_n(&shm_pages_in_use, &used, used + page_count, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return 1;
}

static void shm_budget_return(uint64_t page_count) { __atomic_sub_fetch(&shm_pages_in_use, page_count, __ATOMIC_RELAXED); }

static uint64_t shm_mmap_phys(vnode_t *vn, uint64_t offset, uint64_t *size_out) {
    shm_obj_t *obj = (shm_obj_t *)vn->private;
    if (!obj || !obj->phys_base || offset >= obj->size) return 0;
    if (size_out) *size_out = obj->size - offset;
    return obj->phys_base + offset;
}

/* unlink /dev/shm/<name>: the pages go with the last open file or mapping. */
static void shm_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    shm_obj_t *object = vnode->private;
    pmm_free_contiguous((void *)object->phys_base, object->size / SHM_PAGE_SIZE);
    shm_budget_return(object->size / SHM_PAGE_SIZE);
    kfree(object);
    kfree(vnode);
}

static vnode_ops_t shm_ops = {
    .release   = shm_release,
    .read      = null_read,
    .write     = null_write,
    .mmap_phys = shm_mmap_phys,
    .lock_free = 1,
};

vnode_t *devfs_shm_create(const char *name, uint64_t size) {
    if (!name || !size || !g_shm_dir) return (void*)0;

    uint64_t page_count = (size + SHM_PAGE_SIZE - 1) / SHM_PAGE_SIZE;
    if (!shm_budget_reserve(page_count)) return (void*)0;
    shm_obj_t *object = kmalloc(sizeof(shm_obj_t));
    void *physical = object ? pmm_alloc_contiguous(page_count) : (void*)0;
    if (!physical) { kfree(object); shm_budget_return(page_count); serial_puts("[SHM] out of memory\n"); return (void*)0; }

    memory_set(phys_to_virt((uint64_t)physical), 0, page_count * SHM_PAGE_SIZE);
    object->phys_base = (uint64_t)physical;
    object->size      = page_count * SHM_PAGE_SIZE;

    int length = 0;
    while (length < SHM_NAME_MAX - 1 && name[length]) { object->name[length] = name[length]; length++; }
    object->name[length] = '\0';

    vnode_t *vnode = ramfs_create_node(g_shm_dir, object->name, VFS_TYPE_CHR, &shm_ops, object);
    if (!vnode) { pmm_free_contiguous(physical, page_count); kfree(object); shm_budget_return(page_count); return (void*)0; }
    return vnode;
}

/* ── Public init ─────────────────────────────────────────────────── */

void devfs_init(vnode_t *dev_dir) {
    clipboard_init();
    memory_device_create(dev_dir, "null", &null_ops, NULL_DEVICE_MINOR);
    memory_device_create(dev_dir, "zero", &zero_ops, ZERO_DEVICE_MINOR);
    memory_device_create(dev_dir, "random", &random_operations, RANDOM_DEVICE_MINOR);
    memory_device_create(dev_dir, "urandom", &urandom_operations, URANDOM_DEVICE_MINOR);
    ramfs_create_node(dev_dir, "serial",    VFS_TYPE_CHR, &serial_ops,    NULL);
    kmsg_device_create(dev_dir);
    ramfs_create_node(dev_dir, "clipboard", VFS_TYPE_CHR, &clipboard_ops, NULL);
    ramfs_set_access(ramfs_create_node(dev_dir, "fb0", VFS_TYPE_CHR, &fb0_ops, NULL), DEVICE_GROUP_MODE, DEVICE_GROUP_VIDEO);

    /* /dev/input/event0 (keyboard) and event1 (mouse) */
    vnode_t *input_dir = ramfs_mkdir(dev_dir, "input");
    if (input_dir) {
        ramfs_set_access(ramfs_create_node(input_dir, "event0", VFS_TYPE_CHR, &event0_ops, NULL), DEVICE_GROUP_MODE,
                         DEVICE_GROUP_INPUT);
        ramfs_set_access(ramfs_create_node(input_dir, "event1", VFS_TYPE_CHR, &event1_ops, NULL), DEVICE_GROUP_MODE,
                         DEVICE_GROUP_INPUT);
    }

    ntsync_create_device_node(dev_dir);
    pseudoterminal_initialize(dev_dir);

    /* /dev/shm — shared memory objects (Phase M3) */
    g_shm_dir = ramfs_set_access(ramfs_mkdir(dev_dir, "shm"), SHM_DIRECTORY_MODE, 0);

    /* /dev/dri/card0 + renderD128 — DRM/KMS (see docs/drivers/graphics.md); with ocarina.drm=linux Linux's DRM makes them */
    if (!boot_parameters.linux_graphics) drm_create_device_nodes(dev_dir);
    rtc_device_node_create(dev_dir);

    serial_puts("[VFS] devfs: /dev/{null,zero,serial,clipboard,fb0,input/event{0,1},ntsync,shm} registered.\n");
}
