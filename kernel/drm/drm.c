/* kernel/drm/drm.c — DRM core: device nodes, open files, ioctl dispatch, events. See docs/drivers/graphics.md */
#include "drm.h"
#include "drm_private.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "device/device.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/process/task.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define DRM_NODE_PRIMARY        0
#define DRM_NODE_RENDER         1
#define DRM_MAJOR               226
#define DRM_PRIMARY_MINOR       0
#define DRM_RENDER_MINOR        128
#define DRM_IOCTL_BUFFER_SIZE   256
#define DRM_IOCTL_RENDER_ALLOW  1      /* Linux DRM_RENDER_ALLOW */
#define DRM_IOCTL_MASTER        2      /* Linux DRM_MASTER: only the current master may call it */

drm_device_t drm_device = { .master_lock = SLEEP_LOCK_INITIALIZER, .magic_map = ID_TABLE_INITIALIZER(1) };

/* GPU drivers in probe order; the first whose device is present drives card0. */
static const drm_driver_t *const drivers[] = { &virtgpu_driver, &firmware_driver };

/* ── Small helpers ──────────────────────────────────────────────────────── */

/* rep movsb / rep stosb: fast strings (ERMS) without SSE, which kernel code may not use. */
void drm_copy(void *destination, const void *source, uint64_t length) {
    __asm__ volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(length) : : "memory");
}

void drm_zero(void *destination, uint64_t length) {
    __asm__ volatile("rep stosb" : "+D"(destination), "+c"(length) : "a"(0) : "memory");
}

/* ── File descriptors for PRIME buffers and fences ──────────────────────── */

/* The table is referenced, since close_range may unshare it while the ioctl runs without the kernel lock. */
int64_t drm_file_descriptor_install(vnode_t *vnode, uint32_t flags) {
    fd_table_t *table = fd_table_current() ? fd_table_current_reference() : NULL;
    if (!table) return -EBADF;
    open_file_t *file;
    int64_t result = open_file_from_vnode(vnode, "/dmabuf:", flags & DRM_RDWR, &file);
    if (result >= 0) result = fd_install(table, file, 0, (flags & DRM_CLOEXEC) != 0);
    fd_table_release(table);
    return result;
}

int64_t drm_file_descriptor_vnode(int32_t file_descriptor, const vnode_ops_t *operations, vnode_t **vnode) {
    open_file_t *file = fd_table_current() ? fd_get_current_reference(file_descriptor) : NULL;
    if (!file) return -EBADF;
    int64_t result = file->vnode && file->vnode->ops == operations ? 0 : -EINVAL;
    if (!result) {
        vnode_retain(file->vnode);
        *vnode = file->vnode;
    }
    open_file_release(file);
    return result;
}

/* ── Open files (Linux drm_file) ────────────────────────────────────────── */

drm_file_t *drm_master(void) { return __atomic_load_n(&drm_device.master, __ATOMIC_ACQUIRE); }

static void master_store(drm_file_t *file) { __atomic_store_n(&drm_device.master, file, __ATOMIC_RELEASE); }

/* Called with master_lock held. */
static void master_set(drm_file_t *file) {
    master_store(file);
    file->was_master = 1;
}

static drm_file_t *drm_file_create(int render_node) {
    drm_file_t *file = kmalloc(sizeof(drm_file_t));
    if (!file) return NULL;
    drm_zero(file, sizeof(*file));
    file->reference_count = 1;
    file->active_count = 1;
    file->render_node = render_node;
    linux_process_t *process = linux_current_process();
    file->opener_process_id = process ? linux_pid(process) : 0;
    file->handles = (id_table_t)ID_TABLE_INITIALIZER(1);
    file->handle_lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    file->context_lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    file->event_lock = (spinlock_t)SPINLOCK_INITIALIZER;
    if (drm_device.driver->file_open && drm_device.driver->file_open(file)) { kfree(file); return NULL; }
    return file;
}

void drm_file_get(drm_file_t *file) { __atomic_add_fetch(&file->reference_count, 1, __ATOMIC_RELAXED); }

void drm_file_put(drm_file_t *file) {
    if (__atomic_sub_fetch(&file->reference_count, 1, __ATOMIC_ACQ_REL)) return;
    linux_wait_queue_destroy(&file->event_queue);
    kfree(file);
}

/* Last close: like Linux drm_file_free, framebuffers, handles and the context go; objects others hold stay alive. */
void drm_file_activate(drm_file_t *file) { __atomic_add_fetch(&file->active_count, 1, __ATOMIC_RELAXED); }

void drm_file_deactivate(drm_file_t *file) {
    if (__atomic_sub_fetch(&file->active_count, 1, __ATOMIC_ACQ_REL)) return;
    sleep_lock_acquire(&drm_device.master_lock);
    if (drm_master() == file) master_store(NULL);
    if (file->magic) id_table_remove(&drm_device.magic_map, file->magic);
    sleep_lock_release(&drm_device.master_lock);
    drm_mode_file_release(file);
    drm_handles_release(file);
    if (drm_device.driver->file_release) drm_device.driver->file_release(file);
    drm_file_put(file);
}

int drm_event_space_available(drm_file_t *file, uint32_t count) {
    uint64_t flags = spinlock_acquire_save(&file->event_lock);
    int available = file->event_count + file->reserved_events + count <= DRM_EVENT_QUEUE_SIZE;
    spinlock_release_restore(&file->event_lock, flags);
    return available;
}

static void reservation_change(drm_file_t *file, int32_t change) {
    uint64_t flags = spinlock_acquire_save(&file->event_lock);
    file->reserved_events += (uint32_t)change;
    spinlock_release_restore(&file->event_lock, flags);
}

void drm_event_reserve(drm_file_t *file) { reservation_change(file, 1); }
void drm_event_unreserve(drm_file_t *file) { reservation_change(file, -1); }

/* Callers check drm_event_space_available first (Linux drm_event_reserve_init fails the request with ENOMEM). */
void drm_event_queue(drm_file_t *file, const struct drm_event_vblank *event) {
    uint64_t flags = spinlock_acquire_save(&file->event_lock);
    file->events[(file->event_head + file->event_count) % DRM_EVENT_QUEUE_SIZE] = *event;
    __atomic_store_n(&file->event_count, file->event_count + 1, __ATOMIC_RELEASE);
    spinlock_release_restore(&file->event_lock, flags);
    linux_wait_queue_wake(&file->event_queue, POLLIN);
}

static int events_pending(drm_file_t *file) { return __atomic_load_n(&file->event_count, __ATOMIC_ACQUIRE) != 0; }

/* ── Core ioctls ────────────────────────────────────────────────────────── */

/* Linux drm_copy_field: the length is always reported, the string copied only into a non-NULL buffer. */
static int version_field_copy(uint64_t *user_length, uint64_t user_buffer, const char *value) {
    uint64_t length = string_length(value);
    uint64_t copy_length = length < *user_length ? length : *user_length;
    *user_length = length;
    if (!copy_length || !user_buffer) return 0;
    return copy_to_user(user_buffer, value, copy_length);
}

static int64_t drm_version(drm_file_t *file, void *data) {
    (void)file;
    struct drm_version *version = data;
    const drm_driver_t *driver = drm_device.driver;
    version->version_major = driver->version_major;
    version->version_minor = driver->version_minor;
    version->version_patchlevel = driver->version_patchlevel;
    int result = version_field_copy(&version->name_len, version->name, driver->name);
    if (!result) result = version_field_copy(&version->date_len, version->date, driver->date);
    if (!result) result = version_field_copy(&version->desc_len, version->desc, driver->description);
    return result;
}

static int64_t drm_get_cap(drm_file_t *file, void *data) {
    (void)file;
    struct drm_get_cap *request = data;
    switch (request->capability) {
    case DRM_CAP_DUMB_BUFFER:          request->value = 1; return 0;
    case DRM_CAP_VBLANK_HIGH_CRTC:     request->value = 1; return 0;
    case DRM_CAP_DUMB_PREFERRED_DEPTH: request->value = 0; return 0;
    case DRM_CAP_DUMB_PREFER_SHADOW:   request->value = 0; return 0;
    case DRM_CAP_PRIME:                request->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT; return 0;
    case DRM_CAP_TIMESTAMP_MONOTONIC:  request->value = 1; return 0;
    case DRM_CAP_ASYNC_PAGE_FLIP:      request->value = 0; return 0;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:        request->value = DRM_CURSOR_SIZE; return 0;
    case DRM_CAP_ADDFB2_MODIFIERS:     request->value = 0; return 0;
    case DRM_CAP_PAGE_FLIP_TARGET:     request->value = 0; return 0;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT: request->value = 1; return 0;
    case DRM_CAP_SYNCOBJ:
    case DRM_CAP_SYNCOBJ_TIMELINE:     request->value = 0; return 0;
    default:                           return -EINVAL;
    }
}

/* Like Linux drm_setclientcap; the cursor hotspot capability needs an atomic client. */
static int64_t drm_set_client_cap(drm_file_t *file, void *data) {
    struct drm_set_client_cap *request = data;
    if (request->value > 1) return -EINVAL;
    switch (request->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
    case DRM_CLIENT_CAP_ASPECT_RATIO:  return 0;
    case DRM_CLIENT_CAP_ATOMIC:
        file->atomic_modeset = (int)request->value;
        file->universal_planes = file->atomic_modeset;
        return 0;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        file->universal_planes = (int)request->value;
        return 0;
    case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT:
        if (!file->atomic_modeset) return -EINVAL;
        file->cursor_plane_hotspot = (int)request->value;
        return 0;
    default:                           return -EINVAL;
    }
}

/* Like Linux drm_master_check_perm: CAP_SYS_ADMIN, or the opener of a file that was master before. */
static int64_t master_permission_check(const drm_file_t *file) {
    linux_process_t *process = linux_current_process();
    if (!process || capable(CAP_SYS_ADMIN)) return 0;
    return file->was_master && file->opener_process_id == linux_pid(process) ? 0 : -EACCES;
}

/* Like Linux drm_getmagic: one token per file, kept until the file closes. */
static int64_t drm_get_magic(drm_file_t *file, void *data) {
    struct drm_auth *auth = data;
    sleep_lock_acquire(&drm_device.master_lock);
    int64_t result = file->magic || id_table_allocate(&drm_device.magic_map, file, &file->magic) ? 0 : -ENOMEM;
    auth->magic = file->magic;
    sleep_lock_release(&drm_device.master_lock);
    return result;
}

/* Like Linux drm_authmagic: the token is used up; nothing here is gated on authentication (DRI2 era). */
static int64_t drm_auth_magic(drm_file_t *file, void *data) {
    (void)file;
    const struct drm_auth *auth = data;
    sleep_lock_acquire(&drm_device.master_lock);
    int64_t result = auth->magic && id_table_find(&drm_device.magic_map, auth->magic) ? 0 : -EINVAL;
    if (!result) id_table_replace(&drm_device.magic_map, auth->magic, NULL);
    sleep_lock_release(&drm_device.master_lock);
    return result;
}

/* DRM leases are not supported; clients such as wlroots treat EOPNOTSUPP as "no leases". */
static int64_t drm_lease_unsupported(drm_file_t *file, void *data) {
    (void)file; (void)data;
    return -EOPNOTSUPP;
}

static int64_t drm_set_master(drm_file_t *file, void *data) {
    (void)data;
    sleep_lock_acquire(&drm_device.master_lock);
    int64_t result = master_permission_check(file);
    if (!result && drm_master() != file) result = drm_master() ? -EBUSY : 0;
    if (!result) master_set(file);
    sleep_lock_release(&drm_device.master_lock);
    return result;
}

static int64_t drm_drop_master(drm_file_t *file, void *data) {
    (void)data;
    sleep_lock_acquire(&drm_device.master_lock);
    int64_t result = master_permission_check(file);
    if (!result && drm_master() != file) result = -EINVAL;
    if (!result) master_store(NULL);
    sleep_lock_release(&drm_device.master_lock);
    return result;
}

/* Core ioctls indexed by number like Linux drm_ioctls; matching by number lets older and newer struct sizes both work. */
static const drm_ioctl_descriptor_t core_ioctls[] = {
    [DRM_IOCTL_NR(DRM_IOCTL_VERSION)]            = { DRM_IOCTL_VERSION,            drm_version,            DRM_IOCTL_RENDER_ALLOW },
    [DRM_IOCTL_NR(DRM_IOCTL_GET_MAGIC)]          = { DRM_IOCTL_GET_MAGIC,          drm_get_magic,          0 },
    [DRM_IOCTL_NR(DRM_IOCTL_AUTH_MAGIC)]         = { DRM_IOCTL_AUTH_MAGIC,         drm_auth_magic,         DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_GEM_CLOSE)]          = { DRM_IOCTL_GEM_CLOSE,          drm_gem_close,          DRM_IOCTL_RENDER_ALLOW },
    [DRM_IOCTL_NR(DRM_IOCTL_GET_CAP)]            = { DRM_IOCTL_GET_CAP,            drm_get_cap,            DRM_IOCTL_RENDER_ALLOW },
    [DRM_IOCTL_NR(DRM_IOCTL_SET_CLIENT_CAP)]     = { DRM_IOCTL_SET_CLIENT_CAP,     drm_set_client_cap,     0 },
    [DRM_IOCTL_NR(DRM_IOCTL_SET_MASTER)]         = { DRM_IOCTL_SET_MASTER,         drm_set_master,         0 },
    [DRM_IOCTL_NR(DRM_IOCTL_DROP_MASTER)]        = { DRM_IOCTL_DROP_MASTER,        drm_drop_master,        0 },
    [DRM_IOCTL_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD)] = { DRM_IOCTL_PRIME_HANDLE_TO_FD, drm_prime_handle_to_fd, DRM_IOCTL_RENDER_ALLOW },
    [DRM_IOCTL_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE)] = { DRM_IOCTL_PRIME_FD_TO_HANDLE, drm_prime_fd_to_handle, DRM_IOCTL_RENDER_ALLOW },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_CLOSEFB)] = { DRM_IOCTL_MODE_CLOSEFB, drm_mode_closefb, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_WAIT_VBLANK)] = { DRM_IOCTL_WAIT_VBLANK, drm_wait_vblank, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_CURSOR)] = { DRM_IOCTL_MODE_CURSOR, drm_mode_cursor, DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_CURSOR2)] = { DRM_IOCTL_MODE_CURSOR2, drm_mode_cursor, DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETPROPERTY)] = { DRM_IOCTL_MODE_GETPROPERTY, drm_mode_getproperty, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETPROPBLOB)] = { DRM_IOCTL_MODE_GETPROPBLOB, drm_mode_getpropblob, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETFB)] = { DRM_IOCTL_MODE_GETFB, drm_mode_getfb, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETPLANERESOURCES)] = { DRM_IOCTL_MODE_GETPLANERESOURCES, drm_mode_getplaneresources, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETPLANE)] = { DRM_IOCTL_MODE_GETPLANE, drm_mode_getplane, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_SETPLANE)] = { DRM_IOCTL_MODE_SETPLANE, drm_mode_setplane, DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_OBJ_GETPROPERTIES)] = { DRM_IOCTL_MODE_OBJ_GETPROPERTIES, drm_mode_obj_getproperties, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_ATOMIC)] = { DRM_IOCTL_MODE_ATOMIC, drm_mode_atomic, DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_CREATEPROPBLOB)] = { DRM_IOCTL_MODE_CREATEPROPBLOB, drm_mode_createpropblob, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_DESTROYPROPBLOB)] = { DRM_IOCTL_MODE_DESTROYPROPBLOB, drm_mode_destroypropblob, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETFB2)] = { DRM_IOCTL_MODE_GETFB2, drm_mode_getfb2, 0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETRESOURCES)]  = { DRM_IOCTL_MODE_GETRESOURCES,  drm_mode_getresources,  0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_CREATE_LEASE)]  = { DRM_IOCTL_MODE_CREATE_LEASE,  drm_lease_unsupported,  DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_LIST_LESSEES)]  = { DRM_IOCTL_MODE_LIST_LESSEES,  drm_lease_unsupported,  DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GET_LEASE)]     = { DRM_IOCTL_MODE_GET_LEASE,     drm_lease_unsupported,  0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_REVOKE_LEASE)]  = { DRM_IOCTL_MODE_REVOKE_LEASE,  drm_lease_unsupported,  DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETCRTC)]       = { DRM_IOCTL_MODE_GETCRTC,       drm_mode_getcrtc,       0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_SETCRTC)]       = { DRM_IOCTL_MODE_SETCRTC,       drm_mode_setcrtc,       DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETENCODER)]    = { DRM_IOCTL_MODE_GETENCODER,    drm_mode_getencoder,    0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_GETCONNECTOR)]  = { DRM_IOCTL_MODE_GETCONNECTOR,  drm_mode_getconnector,  0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_ADDFB)]         = { DRM_IOCTL_MODE_ADDFB,         drm_mode_addfb,         0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_RMFB)]          = { DRM_IOCTL_MODE_RMFB,          drm_mode_rmfb,          0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_PAGE_FLIP)]     = { DRM_IOCTL_MODE_PAGE_FLIP,     drm_mode_page_flip,     DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_DIRTYFB)]       = { DRM_IOCTL_MODE_DIRTYFB,       drm_mode_dirtyfb,       DRM_IOCTL_MASTER },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_CREATE_DUMB)]   = { DRM_IOCTL_MODE_CREATE_DUMB,   drm_mode_create_dumb,   0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_MAP_DUMB)]      = { DRM_IOCTL_MODE_MAP_DUMB,      drm_mode_map_dumb,      0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_DESTROY_DUMB)]  = { DRM_IOCTL_MODE_DESTROY_DUMB,  drm_mode_destroy_dumb,  0 },
    [DRM_IOCTL_NR(DRM_IOCTL_MODE_ADDFB2)]        = { DRM_IOCTL_MODE_ADDFB2,        drm_mode_addfb2,        0 },
};

static const drm_ioctl_descriptor_t *ioctl_find(uint32_t number) {
    const drm_ioctl_descriptor_t *descriptor = NULL;
    if (number >= DRM_COMMAND_BASE && number < DRM_COMMAND_END) {
        if (number - DRM_COMMAND_BASE < drm_device.driver->ioctl_count) descriptor = &drm_device.driver->ioctls[number - DRM_COMMAND_BASE];
    } else if (number < sizeof(core_ioctls) / sizeof(core_ioctls[0])) {
        descriptor = &core_ioctls[number];
    }
    return descriptor && descriptor->handler ? descriptor : NULL;
}

/* Copies the argument in and out around the handler, like Linux drm_ioctl's kernel-side buffer. */
static int64_t ioctl_run(drm_file_t *file, const drm_ioctl_descriptor_t *descriptor, uint32_t request, uint64_t argument) {
    uint32_t user_size = DRM_IOCTL_SIZE(request);
    uint32_t direction = DRM_IOCTL_DIRECTION(request) & DRM_IOCTL_DIRECTION(descriptor->request);
    uint32_t input_size = (direction & DRM_IOCTL_DIRECTION_WRITE) ? user_size : 0;
    uint32_t output_size = (direction & DRM_IOCTL_DIRECTION_READ) ? user_size : 0;
    uint64_t buffer[DRM_IOCTL_BUFFER_SIZE / sizeof(uint64_t)];
    if (user_size > sizeof(buffer) || DRM_IOCTL_SIZE(descriptor->request) > sizeof(buffer)) return -EINVAL;
    drm_zero(buffer, sizeof(buffer));
    if (copy_from_user(buffer, argument, input_size) < 0) return -EFAULT;
    int64_t result = descriptor->handler(file, buffer);
    if (copy_to_user(argument, buffer, output_size) < 0) return -EFAULT;   /* Linux drm_ioctl copies out whatever the result */
    return result;
}

/* ── File operations of /dev/dri/card0 and renderD128 ───────────────────── */

/* A running ioctl keeps the DRM state alive even if another thread closes the descriptor while it sleeps. */
static int64_t drm_file_ioctl(open_file_t *open_file, uint64_t request, uint64_t argument) {
    drm_file_t *file = open_file->private_data;
    const drm_ioctl_descriptor_t *descriptor = ioctl_find(DRM_IOCTL_NR((uint32_t)request));
    if (!descriptor) return -EINVAL;
    if (file->render_node && !(descriptor->flags & DRM_IOCTL_RENDER_ALLOW)) return -EACCES;
    if ((descriptor->flags & DRM_IOCTL_MASTER) && drm_master() != file) return -EACCES;   /* Linux drm_ioctl_permit */
    drm_file_activate(file);
    int64_t result = ioctl_run(file, descriptor, (uint32_t)request, argument);
    drm_file_deactivate(file);
    return result;
}

/* Moves whole events into the kernel buffer of the read; another reader may have taken them all first. */
static uint64_t events_take(drm_file_t *file, uint8_t *buffer, uint64_t length) {
    uint64_t copied = 0;
    uint64_t flags = spinlock_acquire_save(&file->event_lock);
    while (file->event_count && copied + sizeof(struct drm_event_vblank) <= length) {
        drm_copy(buffer + copied, &file->events[file->event_head], sizeof(struct drm_event_vblank));
        file->event_head = (file->event_head + 1) % DRM_EVENT_QUEUE_SIZE;
        __atomic_store_n(&file->event_count, file->event_count - 1, __ATOMIC_RELEASE);
        copied += sizeof(struct drm_event_vblank);
    }
    spinlock_release_restore(&file->event_lock, flags);
    return copied;
}

/* Like Linux drm_read: blocks for a page-flip event unless O_NONBLOCK; a buffer too small for one event reads 0. */
static int64_t drm_file_read(open_file_t *open_file, void *buffer, uint64_t length) {
    drm_file_t *file = open_file->private_data;
    for (;;) {
        while (!events_pending(file)) {
            int result = file_wait_ready(open_file, POLLIN);
            if (result) return result;
        }
        uint64_t copied = events_take(file, buffer, length);
        if (copied || length < sizeof(struct drm_event_vblank)) return (int64_t)copied;
    }
}

static int drm_file_poll(open_file_t *open_file, poll_table_t *table) {
    drm_file_t *file = open_file->private_data;
    poll_wait(table, &file->event_queue);
    return POLLOUT | (events_pending(file) ? POLLIN : 0);
}

/* The DRM state goes first, then the node reference the open file holds. */
static void drm_file_release(open_file_t *open_file) {
    drm_file_deactivate(open_file->private_data);
    vnode_file_release(open_file);
}

static const file_operations_t drm_file_operations = {
    .read = drm_file_read, .poll = drm_file_poll, .ioctl = drm_file_ioctl, .release = drm_file_release,
    .lock_free = 1, .ioctl_lock_free = 1,
};

/* Every open() gets its own DRM state, as in Linux drm_open; the first primary-node file becomes master (drm_master_open). */
static int drm_node_open(vnode_t *vnode, open_file_t *open_file) {
    drm_file_t *file = drm_file_create((uintptr_t)vnode->private == DRM_NODE_RENDER);
    if (!file) return -ENOMEM;
    sleep_lock_acquire(&drm_device.master_lock);
    if (!file->render_node && !drm_master()) master_set(file);
    sleep_lock_release(&drm_device.master_lock);
    open_file->operations = &drm_file_operations;
    open_file->private_data = file;
    return 0;
}

static vnode_t *drm_node_mmap_redirect(open_file_t *open_file, uint64_t *offset, uint64_t length, int *error) {
    (void)length;
    return drm_gem_mmap_redirect(open_file->private_data, offset, error);
}

static vnode_ops_t drm_node_operations = {
    .open          = drm_node_open,
    .mmap_redirect = drm_node_mmap_redirect,
};

static void device_node_create(vnode_t *dri_directory, const char *name, uintptr_t node_type, uint32_t minor) {
    vnode_t *node = ramfs_create_node(dri_directory, name, VFS_TYPE_CHR, &drm_node_operations, (void *)node_type);
    if (node_type == DRM_NODE_RENDER) ramfs_set_access(node, DEVICE_WORLD_MODE, DEVICE_GROUP_RENDER);
    else ramfs_set_access(node, DEVICE_GROUP_MODE, DEVICE_GROUP_VIDEO);
    if (node) node->represented_device = vfs_device_encode(DRM_MAJOR, minor);
}

static const device_class_t drm_class = { .name = "drm", .node_directory = "dri" };
static device_t card_device, render_device;

void drm_hotplug_notify(void) {
    device_uevent_send_extra(&card_device, DEVICE_ACTION_CHANGE, "HOTPLUG=1");
}

/* Linux layout: the driver's device (PCI function -> virtio0 for virtio-gpu) -> drm/{card0,renderD128}; libdrm walks it. */
static int class_device_add(device_t *device, const char *name, uint32_t minor) {
    text_t text = TEXT_INITIALIZER(device->name);
    text_append(&text, name);
    device->parent = drm_device.driver->device ? drm_device.driver->device() : NULL;
    device->class = &drm_class;
    device->type_name = "drm_minor";
    device->device_number = vfs_device_encode(DRM_MAJOR, minor);
    return device_add(device);
}

void drm_create_device_nodes(vnode_t *dev_directory) {
    for (uint64_t index = 0; index < sizeof(drivers) / sizeof(drivers[0]) && !drm_device.driver; index++)
        if (drivers[index]->probe()) drm_device.driver = drivers[index];
    vnode_t *dri_directory = drm_device.driver ? ramfs_mkdir(dev_directory, "dri") : NULL;
    if (!dri_directory) return;
    drm_mode_initialize();
    device_node_create(dri_directory, "card0", DRM_NODE_PRIMARY, DRM_PRIMARY_MINOR);
    if (drm_device.driver->display_only) {
        if (!class_device_add(&card_device, "card0", DRM_PRIMARY_MINOR))
            serial_puts("[DRM] could not register card0 in sysfs\n");
        serial_puts("[DRM] firmware scanout on card0 (display only)\n");
        return;
    }
    device_node_create(dri_directory, "renderD128", DRM_NODE_RENDER, DRM_RENDER_MINOR);
    if (!class_device_add(&card_device, "card0", DRM_PRIMARY_MINOR) ||
        !class_device_add(&render_device, "renderD128", DRM_RENDER_MINOR))
        serial_puts("[DRM] could not create the /sys entries\n");
    serial_puts("[DRM] /dev/dri/card0 and /dev/dri/renderD128 registered (");
    serial_puts(drm_device.driver->name);
    serial_puts(").\n");
}
