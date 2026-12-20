/* kernel/drivers/camera/video4linux/video_device.c — V4L2 capture nodes /dev/videoN like Linux v4l2-dev.c and v4l2-ioctl.c (see docs/drivers/camera.md). */
#include "video_device.h"
#include "lib/memory.h"
#include "lib/text/text.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include "hal/platform/serial.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "compatibility/linux/file/fd.h"
#include <stddef.h>

#define VIDEO_MAJOR             81
#define VIDEO_PATH_LENGTH       24
#define V4L2_KERNEL_VERSION     ((6u << 16) | (1u << 8))   /* KERNEL_VERSION of the release uname reports */
#define VIDEO_DEVICE_CAPABILITIES (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT)
#define IOCTL_ARGUMENT_MAXIMUM  sizeof(struct v4l2_query_ext_ctrl)
#define IOCTL_SIZE_SHIFT        16
#define IOCTL_SIZE_MASK         0x3FFFu
#define IOCTL_DIRECTION_SHIFT   30
#define EXTENDED_CONTROLS_MAXIMUM 1024   /* Linux V4L2_CID_MAX_CTRLS */
#define DISCONNECTED_POLL_MASK  (POLLERR | POLLHUP | POLLPRI)

static spinlock_t indexes_lock = SPINLOCK_INITIALIZER;
static uint32_t used_indexes;   /* bit n: /dev/videoN is taken */

static video_device_t *video_device_of(const device_t *device) {
    return (video_device_t *)((uint8_t *)device - offsetof(video_device_t, device));
}

static void text_copy(uint8_t *destination, uint32_t capacity, const char *source) {
    text_t text = { (char *)destination, 0, capacity, 0 };
    text_append(&text, source);
}

/* ── Lifetime ──────────────────────────────────────────────────────────── */

static int device_disconnected(const video_device_t *device) { return __atomic_load_n(&device->disconnected, __ATOMIC_ACQUIRE); }

static void device_put(video_device_t *device) {
    if (__atomic_sub_fetch(&device->references, 1, __ATOMIC_ACQ_REL)) return;
    video_queue_free(&device->queue);
    linux_wait_queue_destroy(&device->queue.done_queue);
    serial_puts("[V4L2] video");
    serial_put_decimal((uint64_t)device->index);
    serial_puts(" freed\n");
    device_release(&device->device);
}

static void class_device_release(device_t *class_device) {
    video_device_t *device = video_device_of(class_device);
    device->operations->release(device);
}

static void node_path(const video_device_t *device, char *path) {
    text_t text = { path, 0, VIDEO_PATH_LENGTH, 0 };
    text_append(&text, "/dev/");
    text_append(&text, device->device.name);
}

/* Like the sound nodes: open files keep an unlinked node, and the device, until their last reference. */
static void node_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    video_device_t *device = vnode->private;
    kfree(vnode);
    device_put(device);
}

/* ── Controls (Linux v4l2-ctrls-api.c for integer and boolean controls) ── */

/* Binary search: the controls are sorted by id. */
static int control_index(const video_device_t *device, uint32_t id) {
    uint32_t low = 0, high = device->control_count;
    while (low < high) {
        uint32_t middle = (low + high) / 2;
        if (device->controls[middle].id == id) return (int)middle;
        if (device->controls[middle].id < id) low = middle + 1;
        else high = middle;
    }
    return -1;
}

/* With V4L2_CTRL_FLAG_NEXT_CTRL the first control after id; the next compound control never exists here. */
static int control_query_index(const video_device_t *device, uint32_t id) {
    uint32_t next = id & (V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND);
    uint32_t wanted = id & V4L2_CTRL_ID_MASK;
    if (!next) return control_index(device, wanted);
    if (!(next & V4L2_CTRL_FLAG_NEXT_CTRL)) return -1;
    for (uint32_t index = 0; index < device->control_count; index++)
        if (device->controls[index].id > wanted) return (int)index;
    return -1;
}

static uint32_t control_flags(const video_control_t *control) {
    if (!control->writable) return V4L2_CTRL_FLAG_READ_ONLY;
    return control->readable ? 0 : V4L2_CTRL_FLAG_WRITE_ONLY;
}

static int64_t query_extended(const video_device_t *device, struct v4l2_query_ext_ctrl *query) {
    int index = control_query_index(device, query->id);
    if (index < 0) return -EINVAL;
    const video_control_t *control = &device->controls[index];
    memory_zero(query, sizeof(*query));
    query->id = control->id;
    query->type = control->type;
    text_copy((uint8_t *)query->name, sizeof(query->name), control->name);
    query->minimum = control->minimum;
    query->maximum = control->maximum;
    query->step = (uint64_t)control->step;
    query->default_value = control->default_value;
    query->flags = control_flags(control);
    query->elem_size = sizeof(int32_t);
    query->elems = 1;
    return 0;
}

static int64_t query_control(const video_device_t *device, struct v4l2_queryctrl *query) {
    struct v4l2_query_ext_ctrl extended = { .id = query->id };
    int64_t result = query_extended(device, &extended);
    if (result) return result;
    memory_zero(query, sizeof(*query));
    query->id = extended.id;
    query->type = extended.type;
    memory_copy(query->name, extended.name, sizeof(query->name));
    query->minimum = (int32_t)extended.minimum;
    query->maximum = (int32_t)extended.maximum;
    query->step = (int32_t)extended.step;
    query->default_value = (int32_t)extended.default_value;
    query->flags = extended.flags;
    return 0;
}

/* Linux ROUND_TO_RANGE for integers, !! for booleans. */
static int32_t control_validate(const video_control_t *control, int32_t value) {
    if (control->type == V4L2_CTRL_TYPE_BOOLEAN) return value != 0;
    int64_t clamped = value < control->minimum ? control->minimum : (value > control->maximum ? control->maximum : value);
    int64_t step = control->step > 0 ? control->step : 1;
    int64_t offset = (clamped - control->minimum + step / 2) / step * step;
    int64_t rounded = control->minimum + offset;
    return (int32_t)(rounded > control->maximum ? rounded - step : rounded);
}

static int64_t control_get(video_device_t *device, struct v4l2_control *control) {
    int index = control_index(device, control->id);
    if (index < 0) return -EINVAL;
    if (!device->controls[index].readable) return -EACCES;
    return device->operations->control_get(device, (uint32_t)index, &control->value);
}

static int64_t control_set(video_device_t *device, struct v4l2_control *control) {
    int index = control_index(device, control->id);
    if (index < 0) return -EINVAL;
    if (!device->controls[index].writable) return -EACCES;
    control->value = control_validate(&device->controls[index], control->value);
    return device->operations->control_set(device, (uint32_t)index, control->value);
}

typedef struct {
    video_device_t *device;
    struct v4l2_ext_controls *controls;
    uint32_t request;
} extended_call_t;

static int64_t extended_element(const extended_call_t *call, uint32_t element, int apply) {
    uint64_t address = call->controls->controls + element * sizeof(struct v4l2_ext_control);
    struct v4l2_ext_control value;
    if (copy_from_user(&value, address, sizeof(value)) < 0) return -EFAULT;
    int index = control_index(call->device, value.id);
    if (index < 0) return -EINVAL;
    const video_control_t *control = &call->device->controls[index];
    if (call->request == VIDIOC_G_EXT_CTRLS && call->controls->which == V4L2_CTRL_WHICH_DEF_VAL) {
        value.value = control->default_value;
    } else if (call->request == VIDIOC_G_EXT_CTRLS) {
        if (!control->readable) return -EACCES;
        int32_t current = 0;
        int64_t result = apply ? call->device->operations->control_get(call->device, (uint32_t)index, &current) : 0;
        if (result) return result;
        value.value = current;
    } else {
        if (!control->writable) return -EACCES;
        value.value = control_validate(control, value.value);
        int64_t result = apply && call->request == VIDIOC_S_EXT_CTRLS
            ? call->device->operations->control_set(call->device, (uint32_t)index, value.value) : 0;
        if (result) return result;
    }
    return apply && copy_to_user(address, &value, sizeof(value)) < 0 ? -EFAULT : 0;
}

static int which_valid(uint32_t which, uint32_t request) {
    if (which == V4L2_CTRL_WHICH_DEF_VAL) return request == VIDIOC_G_EXT_CTRLS;
    return which == V4L2_CTRL_WHICH_CUR_VAL || (which & ~V4L2_CTRL_CLASS_MASK) == 0;
}

/* Linux try_set_ext_ctrls_common: every id is checked first; a failed check of S_EXT_CTRLS reports error_idx = count. */
static int64_t extended_controls(video_device_t *device, struct v4l2_ext_controls *controls, uint32_t request) {
    extended_call_t call = { device, controls, request };
    controls->error_idx = controls->count;
    if (!which_valid(controls->which, request) || controls->count > EXTENDED_CONTROLS_MAXIMUM) return -EINVAL;
    for (uint32_t element = 0; element < controls->count; element++) {
        int64_t result = extended_element(&call, element, 0);
        if (result) {
            if (request != VIDIOC_S_EXT_CTRLS) controls->error_idx = element;
            return result;
        }
    }
    for (uint32_t element = 0; element < controls->count; element++) {
        int64_t result = extended_element(&call, element, 1);
        if (result) {
            controls->error_idx = element;
            return result;
        }
    }
    return 0;
}

/* ── Device ioctls ─────────────────────────────────────────────────────── */

static int64_t capability_fill(const video_device_t *device, struct v4l2_capability *capability) {
    memory_zero(capability, sizeof(*capability));
    text_copy(capability->driver, sizeof(capability->driver), device->driver_name);
    text_copy(capability->card, sizeof(capability->card), device->card);
    text_copy(capability->bus_info, sizeof(capability->bus_info), device->bus_info);
    capability->version = V4L2_KERNEL_VERSION;
    capability->device_caps = VIDEO_DEVICE_CAPABILITIES;
    capability->capabilities = VIDEO_DEVICE_CAPABILITIES | V4L2_CAP_DEVICE_CAPS;
    return 0;
}

static int64_t input_enumerate(const video_device_t *device, struct v4l2_input *input) {
    if (input->index != 0) return -EINVAL;
    memory_zero(input, sizeof(*input));
    text_copy(input->name, sizeof(input->name), device->input_name);
    input->type = V4L2_INPUT_TYPE_CAMERA;
    return 0;
}

/* queue->streaming changes only here, under the device lock and the queue lock both. */
static int64_t stream_on(video_device_t *device, int32_t type) {
    video_queue_t *queue = &device->queue;
    if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE) return -EINVAL;
    if (queue->streaming) return 0;
    int result = video_queue_stream_on(queue);
    if (result == 0) result = device->operations->stream_start(device);
    if (result) video_queue_stream_off(queue, 0);
    return result;
}

static void stream_stop(video_device_t *device) {
    if (device->queue.streaming) device->operations->stream_stop(device);
    video_queue_stream_off(&device->queue, (uint8_t)device_disconnected(device));
}

static int64_t stream_off(video_device_t *device, int32_t type) {
    if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE) return -EINVAL;
    stream_stop(device);
    return 0;
}

static int64_t buffers_request(video_device_t *device, const open_file_t *file, struct v4l2_requestbuffers *request) {
    int64_t result = video_queue_request(&device->queue, request, device->operations->frame_bytes(device));
    if (result == 0) device->queue.owner = device->queue.count ? file : NULL;
    return result;
}

/* The ioctls of the queue's owner (Linux vb2_queue_is_busy): another file gets EBUSY. */
static int64_t owner_ioctl(video_device_t *device, open_file_t *file, uint32_t request, void *argument) {
    video_queue_t *queue = &device->queue;
    switch (request) {
    case VIDIOC_REQBUFS:   return buffers_request(device, file, argument);
    case VIDIOC_QBUF:      return video_queue_enqueue(queue, argument);
    case VIDIOC_DQBUF:     return video_queue_dequeue(queue, argument, (file->status_flags & O_NONBLOCK) != 0, &device->lock);
    case VIDIOC_EXPBUF:    return video_queue_export(queue, argument);
    case VIDIOC_STREAMON:  return stream_on(device, *(int32_t *)argument);
    case VIDIOC_STREAMOFF: return stream_off(device, *(int32_t *)argument);
    default:               return device->operations->ioctl(device, request, argument);
    }
}

static int owner_only(uint32_t request) {
    return request == VIDIOC_REQBUFS || request == VIDIOC_QBUF || request == VIDIOC_DQBUF || request == VIDIOC_EXPBUF
        || request == VIDIOC_STREAMON || request == VIDIOC_STREAMOFF || request == VIDIOC_S_FMT || request == VIDIOC_S_PARM;
}

static int64_t device_ioctl(video_device_t *device, open_file_t *file, uint32_t request, void *argument) {
    switch (request) {
    case VIDIOC_QUERYCAP:       return capability_fill(device, argument);
    case VIDIOC_ENUMINPUT:      return input_enumerate(device, argument);
    case VIDIOC_G_INPUT:        *(int32_t *)argument = 0; return 0;
    case VIDIOC_S_INPUT:        return *(int32_t *)argument == 0 ? 0 : -EINVAL;
    case VIDIOC_QUERYCTRL:      return query_control(device, argument);
    case VIDIOC_QUERY_EXT_CTRL: return query_extended(device, argument);
    case VIDIOC_G_CTRL:         return control_get(device, argument);
    case VIDIOC_S_CTRL:         return control_set(device, argument);
    case VIDIOC_G_EXT_CTRLS:
    case VIDIOC_S_EXT_CTRLS:
    case VIDIOC_TRY_EXT_CTRLS:  return extended_controls(device, argument, request);
    case VIDIOC_QUERYBUF:       return video_queue_query(&device->queue, argument);
    default: break;
    }
    if (owner_only(request) && device->queue.owner && device->queue.owner != file) return -EBUSY;
    return owner_ioctl(device, file, request, argument);
}

/* ── File operations ───────────────────────────────────────────────────── */

static int extended_request(uint32_t request) {
    return request == VIDIOC_G_EXT_CTRLS || request == VIDIOC_S_EXT_CTRLS || request == VIDIOC_TRY_EXT_CTRLS;
}

/* Like Linux video_usercopy: the argument is copied in by its _IOC size and out on success (error_idx always). */
static int64_t video_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    video_device_t *device = file->private_data;
    uint32_t size = ((uint32_t)request >> IOCTL_SIZE_SHIFT) & IOCTL_SIZE_MASK;
    uint32_t direction = (uint32_t)request >> IOCTL_DIRECTION_SHIFT;
    uint64_t buffer[IOCTL_ARGUMENT_MAXIMUM / sizeof(uint64_t)];
    if (size > sizeof(buffer)) return -ENOTTY;
    memory_zero(buffer, sizeof(buffer));
    if ((direction & LINUX_IOC_WRITE) && copy_from_user(buffer, argument, size) < 0) return -EFAULT;
    sleep_lock_acquire(&device->lock);
    int64_t result = device_disconnected(device) ? -ENODEV : device_ioctl(device, file, (uint32_t)request, buffer);
    sleep_lock_release(&device->lock);
    if ((result == 0 || extended_request((uint32_t)request)) && (direction & LINUX_IOC_READ) && copy_to_user(argument, buffer, size) < 0)
        return -EFAULT;
    return result;
}

static int video_file_poll(open_file_t *file, poll_table_t *table) {
    video_device_t *device = file->private_data;
    if (device_disconnected(device)) return DISCONNECTED_POLL_MASK;
    return video_queue_poll(&device->queue, table);
}

/* Like Linux vb2_fop_release: the owner's close stops the stream and frees the buffers. */
static void video_file_release(open_file_t *file) {
    video_device_t *device = file->private_data;
    sleep_lock_acquire(&device->lock);
    if (device->queue.owner == file) {
        stream_stop(device);
        video_queue_free(&device->queue);
    }
    sleep_lock_release(&device->lock);
    vnode_file_release(file);
}

static const file_operations_t video_file_operations = {
    .poll = video_file_poll, .ioctl = video_file_ioctl, .release = video_file_release, .lock_free = 1,
};

static int node_open(vnode_t *vnode, open_file_t *file) {
    video_device_t *device = vnode->private;
    if (device_disconnected(device)) return -ENODEV;
    file->operations = &video_file_operations;
    file->private_data = device;
    return 0;
}

static vnode_t *node_map(open_file_t *file, uint64_t *offset, uint64_t length, int *error) {
    (void)length;   /* video_queue_map checks the offset against the buffer it names */
    video_device_t *device = file->private_data;   /* no device lock: mmap holds the address-space lock (docs/drivers/camera.md) */
    *error = -ENODEV;
    return device_disconnected(device) ? NULL : video_queue_map(&device->queue, offset, error);
}

static vnode_ops_t node_operations = { .open = node_open, .release = node_release, .mmap_redirect = node_map };

/* ── Registration ──────────────────────────────────────────────────────── */

static int name_show(void *object, text_t *text) { return text_append_line(text, video_device_of(object)->card); }
static int index_show(void *object, text_t *text) { (void)object; return text_append_decimal_line(text, 0); }
static const device_attribute_t name_attribute = { "name", SYSFS_READ_ONLY, name_show, NULL };
static const device_attribute_t index_attribute = { "index", SYSFS_READ_ONLY, index_show, NULL };
static const device_attribute_t *const video_attributes[] = { &name_attribute, &index_attribute, NULL };
static const device_class_t video_class = { .name = "video4linux", .device_attributes = video_attributes };

static int index_take(void) {
    uint64_t flags = spinlock_acquire_save(&indexes_lock);
    uint32_t free = ~used_indexes & ((1u << VIDEO_DEVICE_MAXIMUM) - 1);
    int index = free ? __builtin_ctz(free) : -1;
    if (index >= 0) used_indexes |= 1u << index;
    spinlock_release_restore(&indexes_lock, flags);
    return index;
}

static void index_put(int index) {
    uint64_t flags = spinlock_acquire_save(&indexes_lock);
    used_indexes &= ~(1u << index);
    spinlock_release_restore(&indexes_lock, flags);
}

static int node_create(video_device_t *device) {
    vnode_t *device_directory;
    if (vfs_lookup("/dev", &device_directory) != 0) return -1;
    vnode_t *node = ramfs_create_node(device_directory, device->device.name, VFS_TYPE_CHR, &node_operations, device);
    vnode_release(device_directory);
    if (!node || !ramfs_set_access(node, DEVICE_GROUP_MODE, DEVICE_GROUP_VIDEO)) return -1;
    node->represented_device = device->device.device_number;
    __atomic_add_fetch(&device->references, 1, __ATOMIC_RELAXED);
    return 0;
}

static void device_log(const video_device_t *device) {
    serial_puts("[V4L2] ");
    serial_puts(device->device.name);
    serial_puts(": ");
    serial_puts(device->card);
    serial_puts(" (");
    serial_puts(device->driver_name);
    serial_puts(", ");
    serial_puts(device->bus_info);
    serial_puts(")\n");
}

int video_device_register(video_device_t *device) {
    int index = index_take();
    if (index < 0) {
        device->operations->release(device);
        return -1;
    }
    device->index = index;
    device->references = 1;
    device->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    text_t name = TEXT_INITIALIZER(device->device.name);
    text_append(&name, "video");
    text_append_decimal(&name, (uint64_t)index);
    device->device.parent = device->parent;
    device->device.class = &video_class;
    device->device.device_number = vfs_device_encode(VIDEO_MAJOR, (uint32_t)index);
    device->device.release = class_device_release;
    if (!device_add(&device->device)) {
        index_put(index);
        device_remove(&device->device);   /* drops the only reference: class_device_release frees the driver */
        return -1;
    }
    device_retain(&device->device);
    if (node_create(device) != 0) {
        video_device_disconnect(device);
        return -1;
    }
    device_log(device);
    return 0;
}

void video_device_disconnect(video_device_t *device) {
    sleep_lock_acquire(&device->lock);
    __atomic_store_n(&device->disconnected, 1, __ATOMIC_RELEASE);
    stream_stop(device);
    sleep_lock_release(&device->lock);
    index_put(device->index);
    char path[VIDEO_PATH_LENGTH];
    node_path(device, path);
    vfs_unlink(path, 0);
    device_remove(&device->device);
    serial_puts("[V4L2] ");
    serial_puts(device->device.name);
    serial_puts(" disconnected\n");
    device_put(device);
}
