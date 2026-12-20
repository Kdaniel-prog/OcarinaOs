/* kernel/drivers/input/evdev/evdev.c — per-device /dev/input/eventN nodes with the Linux evdev ABI (see docs/drivers/input.md). */
#include "evdev.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "vfs/vfs.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/heap/heap.h"
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/process/wait.h"
#include "mm/virtual/user_memory.h"
#include "device/device.h"
#include "hal/cpu/spinlock.h"
#include "power/sleep/system_sleep.h"
#include <stddef.h>

#define EVDEV_FIRST_NUMBER     2
#define INPUT_MAJOR            13
#define EVDEV_MINOR_BASE       64
#define HEX_DIGITS_ID          4
#define HEX_DIGITS_WORD        16
#define EVDEV_LAST_NUMBER      31
#define EVDEV_NAME_LENGTH      64
#define EVDEV_RING_EVENTS      64
#define EVDEV_AXIS_MAXIMUM     16
#define EVDEV_KEY_BYTES        96      /* KEY_MAX 0x2FF */
#define EVDEV_SWITCH_COUNT     32      /* SW_MAX 0x10 fits */
#define EVDEV_VERSION          0x010001
#define SYN_DROPPED            3
#define NANOSECONDS_PER_SECOND      1000000000ull
#define NANOSECONDS_PER_MICROSECOND 1000ull

#define EVDEV_IOCTL_TYPE       'E'
#define EVDEV_GET_VERSION      0x01
#define EVDEV_GET_ID           0x02
#define EVDEV_GET_NAME         0x06
#define EVDEV_GET_PHYSICAL     0x07
#define EVDEV_GET_UNIQUE       0x08
#define EVDEV_GET_PROPERTIES   0x09
#define EVDEV_GET_KEY_STATE    0x18
#define EVDEV_GET_LED_STATE    0x19
#define EVDEV_GET_SOUND_STATE  0x1A
#define EVDEV_GET_SWITCH_STATE 0x1B
#define EVDEV_GET_BITS_FIRST   0x20
#define EVDEV_GET_BITS_LAST    0x3F
#define EVDEV_GET_AXIS_FIRST   0x40
#define EVDEV_GET_AXIS_LAST    0x7F
#define EVDEV_GRAB             0x90
#define EVDEV_SET_CLOCK        0xA0

typedef struct {
    uint64_t seconds;
    uint64_t microseconds;
    uint16_t type;
    uint16_t code;
    int32_t  value;
} input_event_t;

typedef struct {
    uint16_t bus_type;
    uint16_t vendor;
    uint16_t product;
    uint16_t version;
} input_id_t;

typedef struct {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
} input_absinfo_t;

typedef struct {
    uint16_t        code;
    input_absinfo_t info;
} evdev_axis_t;

struct evdev_device {
    vnode_t      *vnode;
    int           number;
    int           gone;
    uint32_t      open_files;
    linux_wait_queue_t queue;   /* readers poll it; interrupt handlers defer the wake-up */
    spinlock_t    lock;         /* the ring and the key, switch and axis state: interrupt handlers emit */
    char          name[EVDEV_NAME_LENGTH];
    input_id_t    id;
    uint32_t      event_types;
    uint8_t       keys[EVDEV_KEY_BYTES];
    uint8_t       key_state[EVDEV_KEY_BYTES];
    uint32_t      switches;
    uint32_t      switch_state;
    uint16_t      relative_axes;
    uint64_t      absolute_axes;
    evdev_axis_t  axes[EVDEV_AXIS_MAXIMUM];
    int           axis_count;
    input_event_t ring[EVDEV_RING_EVENTS];
    uint32_t      ring_head;
    uint32_t      ring_tail;
    device_t      input_device;   /* /sys/class/input/inputN */
    device_t      event_device;   /* /sys/class/input/eventN, the node's 13:64+N */
};

static uint32_t numbers_in_use;

static void bytes_copy(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    while (length--) *to++ = *from++;
}

static void bytes_zero(void *destination, uint64_t length) {
    uint8_t *to = destination;
    while (length--) *to++ = 0;
}

static void bit_set(uint8_t *bits, uint16_t bit) { bits[bit / 8] |= (uint8_t)(1u << (bit % 8)); }

evdev_device_t *evdev_create(const char *name, uint16_t bus_type, uint16_t vendor, uint16_t product) {
    evdev_device_t *device = kmalloc(sizeof(evdev_device_t));
    if (!device) return NULL;
    bytes_zero(device, sizeof(*device));
    for (int index = 0; name[index] && index < EVDEV_NAME_LENGTH - 1; index++) device->name[index] = name[index];
    device->id = (input_id_t){ bus_type, vendor, product, 1 };
    device->event_types = 1u << EV_SYN;
    return device;
}

void evdev_set_capability(evdev_device_t *device, uint16_t type, uint16_t code) {
    device->event_types |= 1u << type;
    if (type == EV_KEY && code < EVDEV_KEY_BYTES * 8) bit_set(device->keys, code);
    if (type == EV_SW && code < EVDEV_SWITCH_COUNT) device->switches |= 1u << code;
    if (type == EV_REL && code < 16) device->relative_axes |= (uint16_t)(1u << code);
    if (type == EV_ABS && code < 64) device->absolute_axes |= 1ull << code;
}

static evdev_axis_t *axis_find(evdev_device_t *device, uint16_t code) {
    for (int index = 0; index < device->axis_count; index++)
        if (device->axes[index].code == code) return &device->axes[index];
    return NULL;
}

void evdev_set_axis(evdev_device_t *device, uint16_t code, int32_t minimum, int32_t maximum, int32_t fuzz, int32_t flat) {
    evdev_axis_t *axis = axis_find(device, code);
    if (!axis) {
        if (device->axis_count == EVDEV_AXIS_MAXIMUM) return;
        axis = &device->axes[device->axis_count++];
    }
    axis->code = code;
    axis->info = (input_absinfo_t){ 0, minimum, maximum, fuzz, flat, 0 };
    evdev_set_capability(device, EV_ABS, code);
}

static void ring_push(evdev_device_t *device, uint16_t type, uint16_t code, int32_t value) {
    uint32_t next = (device->ring_tail + 1) % EVDEV_RING_EVENTS;
    if (next == device->ring_head) {
        // Linux semantics: drop what is queued and tell the reader with SYN_DROPPED.
        device->ring_head = device->ring_tail;
        type = EV_SYN;
        code = SYN_DROPPED;
        value = 0;
        next = (device->ring_tail + 1) % EVDEV_RING_EVENTS;
    }
    uint64_t now = system_timer_nanoseconds();
    device->ring[device->ring_tail] = (input_event_t){
        now / NANOSECONDS_PER_SECOND, (now % NANOSECONDS_PER_SECOND) / NANOSECONDS_PER_MICROSECOND, type, code, value };
    device->ring_tail = next;
}

static void state_update(evdev_device_t *device, uint16_t type, uint16_t code, int32_t value) {
    if (type == EV_KEY && code < EVDEV_KEY_BYTES * 8) {
        if (value) bit_set(device->key_state, code);
        else device->key_state[code / 8] &= (uint8_t)~(1u << (code % 8));
    }
    if (type == EV_SW && code < EVDEV_SWITCH_COUNT) {
        if (value) device->switch_state |= 1u << code;
        else device->switch_state &= ~(1u << code);
    }
    if (type == EV_ABS) {
        evdev_axis_t *axis = axis_find(device, code);
        if (axis) axis->info.value = value;
    }
}

void evdev_emit(evdev_device_t *device, uint16_t type, uint16_t code, int32_t value) {
    if (device->gone) return;
    if (type == EV_KEY && value) system_sleep_wakeup_event();   // a key or button press ends s2idle
    uint64_t flags = spinlock_acquire_save(&device->lock);
    state_update(device, type, code, value);
    ring_push(device, type, code, value);
    spinlock_release_restore(&device->lock, flags);
    if (type == EV_SYN) linux_wait_queue_wake_deferred(&device->queue, POLLIN);
}

static void number_release(int number) { __atomic_fetch_and(&numbers_in_use, ~(1u << number), __ATOMIC_RELEASE); }

/* The lowest free node number, taken atomically: a device may go while another registers. */
static int number_claim(void) {
    for (int number = EVDEV_FIRST_NUMBER; number <= EVDEV_LAST_NUMBER; number++)
        if (!(__atomic_fetch_or(&numbers_in_use, 1u << number, __ATOMIC_ACQ_REL) & (1u << number))) return number;
    return -1;
}

static void evdev_free(evdev_device_t *device) {
    number_release(device->number);
    linux_wait_queue_destroy(&device->queue);
    kfree(device->vnode);
    kfree(device);
}

static int evdev_open(vnode_t *vnode, struct open_file *file) {
    (void)file;
    evdev_device_t *device = vnode->private;
    if (device->gone) return -ENODEV;
    __atomic_add_fetch(&device->open_files, 1, __ATOMIC_RELAXED);
    return 0;
}

static void evdev_close(vnode_t *vnode, struct open_file *file) {
    (void)file;
    __atomic_sub_fetch(&((evdev_device_t *)vnode->private)->open_files, 1, __ATOMIC_RELAXED);
}

int evdev_has_readers(const evdev_device_t *device) { return __atomic_load_n(&device->open_files, __ATOMIC_RELAXED) != 0; }

/* After unplug the node is unlinked; open files and dentries keep the device until the last reference. */
static void evdev_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode) && vnode->link_count == 0) evdev_free(vnode->private);
}

/* Never blocks (readers poll first); after unplug the queued key releases are read before -ENODEV (docs/drivers/input.md). */
static int64_t evdev_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)offset;
    evdev_device_t *device = vnode->private;
    if (length < sizeof(input_event_t)) return -EINVAL;
    if (__atomic_load_n(&device->ring_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&device->ring_tail, __ATOMIC_ACQUIRE))
        return device->gone ? -ENODEV : -EAGAIN;
    uint64_t copied = 0;
    uint64_t flags = spinlock_acquire_save(&device->lock);
    while (device->ring_head != device->ring_tail && copied + sizeof(input_event_t) <= length) {
        bytes_copy((uint8_t *)buffer + copied, &device->ring[device->ring_head], sizeof(input_event_t));
        device->ring_head = (device->ring_head + 1) % EVDEV_RING_EVENTS;
        copied += sizeof(input_event_t);
    }
    spinlock_release_restore(&device->lock, flags);
    return copied ? (int64_t)copied : -EAGAIN;
}

static int evdev_poll(vnode_t *vnode, int events, poll_table_t *table) {
    evdev_device_t *device = vnode->private;
    poll_wait(table, &device->queue);
    int readable = (events & POLLIN) && __atomic_load_n(&device->ring_head, __ATOMIC_ACQUIRE) !=
                   __atomic_load_n(&device->ring_tail, __ATOMIC_ACQUIRE) ? POLLIN : 0;
    return device->gone ? readable | POLLERR | POLLHUP : readable;
}


/* Copies a bitmap or string reply, truncated to the caller's buffer; returns the bytes copied. */
static int64_t reply(uint64_t argument, uint64_t capacity, const void *data, uint64_t length) {
    if (length > capacity) length = capacity;
    if (copy_to_user(argument, data, length) < 0) return -EFAULT;
    return (int64_t)length;
}

typedef struct {
    uint64_t argument;   /* the caller's buffer */
    uint64_t capacity;
} reply_target_t;

/* Key, switch or axis state copied under the lock, then out to the caller without it. */
static int64_t state_reply(evdev_device_t *device, const void *state, uint64_t length, const reply_target_t *target) {
    uint8_t snapshot[EVDEV_KEY_BYTES];
    uint64_t flags = spinlock_acquire_save(&device->lock);
    bytes_copy(snapshot, state, length);
    spinlock_release_restore(&device->lock, flags);
    return reply(target->argument, target->capacity, snapshot, length);
}

static int64_t evdev_bits(evdev_device_t *device, uint8_t type, uint64_t argument, uint64_t capacity) {
    static const uint8_t none[1] = { 0 };
    uint64_t bits = 0;
    switch (type) {
    case 0:      bits = device->event_types; return reply(argument, capacity, &bits, sizeof(uint32_t));
    case EV_KEY: return reply(argument, capacity, device->keys, sizeof(device->keys));
    case EV_REL: bits = device->relative_axes; return reply(argument, capacity, &bits, sizeof(uint16_t));
    case EV_ABS: return reply(argument, capacity, &device->absolute_axes, sizeof(uint64_t));
    case EV_SW:  return reply(argument, capacity, &device->switches, sizeof(device->switches));
    default:     return reply(argument, capacity, none, sizeof(none));
    }
}

static int64_t evdev_ioctl(vnode_t *vnode, uint64_t request, uint64_t argument) {
    evdev_device_t *device = vnode->private;
    if (device->gone) return -ENODEV;
    if (((request >> 8) & 0xFF) != EVDEV_IOCTL_TYPE) return -ENOTTY;
    uint8_t number = (uint8_t)request;
    uint64_t size = (request >> 16) & 0x3FFF;
    reply_target_t target = { .argument = argument, .capacity = size };
    static const uint8_t empty[EVDEV_KEY_BYTES];
    if (number >= EVDEV_GET_BITS_FIRST && number <= EVDEV_GET_BITS_LAST)
        return evdev_bits(device, (uint8_t)(number - EVDEV_GET_BITS_FIRST), argument, size);
    if (number >= EVDEV_GET_AXIS_FIRST && number <= EVDEV_GET_AXIS_LAST) {
        evdev_axis_t *axis = axis_find(device, (uint16_t)(number - EVDEV_GET_AXIS_FIRST));
        if (!axis) return -EINVAL;
        return state_reply(device, &axis->info, sizeof(input_absinfo_t), &target) < 0 ? -EFAULT : 0;
    }
    switch (number) {
    case EVDEV_GET_VERSION: {
        int32_t version = EVDEV_VERSION;
        return reply(argument, size, &version, sizeof(version)) < 0 ? -EFAULT : 0;
    }
    case EVDEV_GET_ID:           return reply(argument, size, &device->id, sizeof(device->id)) < 0 ? -EFAULT : 0;
    case EVDEV_GET_NAME: {
        uint64_t length = 0;
        while (device->name[length]) length++;
        return reply(argument, size, device->name, length + 1);
    }
    case EVDEV_GET_PHYSICAL:
    case EVDEV_GET_UNIQUE:       return -ENOENT;
    case EVDEV_GET_PROPERTIES:
    case EVDEV_GET_LED_STATE:
    case EVDEV_GET_SOUND_STATE:  return reply(argument, size, empty, sizeof(empty));
    case EVDEV_GET_SWITCH_STATE: return state_reply(device, &device->switch_state, sizeof(device->switch_state), &target);
    case EVDEV_GET_KEY_STATE:    return state_reply(device, device->key_state, sizeof(device->key_state), &target);
    case EVDEV_GRAB:
    case EVDEV_SET_CLOCK:        return 0;
    default:                     return -EINVAL;
    }
}

/* lock_free: the device lock serializes with the interrupt handlers, the VFS lock with unplug (filesystems.md, "Locking"). */
static vnode_ops_t evdev_operations = {
    .open = evdev_open, .close = evdev_close, .release = evdev_release, .read = evdev_read, .poll = evdev_poll, .ioctl = evdev_ioctl,
    .lock_free = 1,
};

static void node_name(char name[12], int number) {
    const char *prefix = "event";
    int length = 0;
    while (prefix[length]) { name[length] = prefix[length]; length++; }
    if (number >= 10) name[length++] = (char)('0' + number / 10);
    name[length++] = (char)('0' + number % 10);
    name[length] = '\0';
}

static void log_device(const evdev_device_t *device, const char *node) {
    serial_puts("[evdev] /dev/input/");
    serial_puts(node);
    serial_puts(": ");
    serial_puts(device->name);
    for (int index = 0; index < device->axis_count; index++) {
        serial_puts(index ? ", " : " abs ");
        serial_put_decimal(device->axes[index].code);
        serial_puts("=");
        if (device->axes[index].info.minimum < 0) serial_puts("-");
        int32_t minimum = device->axes[index].info.minimum;
        serial_put_decimal((uint64_t)(minimum < 0 ? -(int64_t)minimum : minimum));
        serial_puts("..");
        serial_put_decimal((uint64_t)device->axes[index].info.maximum);
    }
    int key_count = 0;
    for (int bit = 0; bit < EVDEV_KEY_BYTES * 8; bit++) key_count += (device->keys[bit / 8] >> (bit % 8)) & 1;
    serial_puts(", ");
    serial_put_decimal((uint64_t)key_count);
    serial_puts(" keys\n");
}

static evdev_device_t *input_of(const void *object) {
    return (evdev_device_t *)((char *)object - offsetof(evdev_device_t, input_device));
}

static uint64_t bitmap_word(const uint8_t *bits, int byte_count, int word) {
    uint64_t value = 0;
    for (int byte = 7; byte >= 0; byte--) {
        int index = word * 8 + byte;
        value = value << 8 | (index < byte_count ? bits[index] : 0);
    }
    return value;
}

/* input_print_bitmap: 64-bit words from the highest non-zero one down, the first without padding. */
static void bitmap_append(text_t *text, const void *bits, int byte_count) {
    int word = (byte_count + 7) / 8 - 1;
    while (word > 0 && !bitmap_word(bits, byte_count, word)) word--;
    text_append_hex_short(text, bitmap_word(bits, byte_count, word), 0);
    while (--word >= 0) {
        text_append(text, " ");
        text_append_hex(text, bitmap_word(bits, byte_count, word), HEX_DIGITS_WORD, 0);
    }
}

static int bitmap_line(text_t *text, const void *bits, int byte_count) {
    bitmap_append(text, bits, byte_count);
    text_append(text, "\n");
    return 0;
}

static int id_line(text_t *text, uint16_t value) {
    text_append_hex(text, value, HEX_DIGITS_ID, 0);
    text_append(text, "\n");
    return 0;
}

static int name_show(void *object, text_t *text) {
    text_append(text, input_of(object)->name);
    text_append(text, "\n");
    return 0;
}

static int empty_show(void *object, text_t *text) { (void)object; text_append(text, "\n"); return 0; }
static int properties_show(void *object, text_t *text) { (void)object; text_append(text, "0\n"); return 0; }
static int bus_type_show(void *object, text_t *text) { return id_line(text, input_of(object)->id.bus_type); }
static int vendor_show(void *object, text_t *text) { return id_line(text, input_of(object)->id.vendor); }
static int product_show(void *object, text_t *text) { return id_line(text, input_of(object)->id.product); }
static int version_show(void *object, text_t *text) { return id_line(text, input_of(object)->id.version); }

static int event_types_show(void *object, text_t *text) {
    const evdev_device_t *device = input_of(object);
    return bitmap_line(text, &device->event_types, sizeof(device->event_types));
}

static int keys_show(void *object, text_t *text) { return bitmap_line(text, input_of(object)->keys, EVDEV_KEY_BYTES); }

static int relative_show(void *object, text_t *text) {
    const evdev_device_t *device = input_of(object);
    return bitmap_line(text, &device->relative_axes, sizeof(device->relative_axes));
}

static int absolute_show(void *object, text_t *text) {
    const evdev_device_t *device = input_of(object);
    return bitmap_line(text, &device->absolute_axes, sizeof(device->absolute_axes));
}

static const device_attribute_t name_attribute = { "name", SYSFS_READ_ONLY, name_show, NULL };
static const device_attribute_t physical_attribute = { "phys", SYSFS_READ_ONLY, empty_show, NULL };
static const device_attribute_t unique_attribute = { "uniq", SYSFS_READ_ONLY, empty_show, NULL };
static const device_attribute_t properties_attribute = { "properties", SYSFS_READ_ONLY, properties_show, NULL };
static const device_attribute_t *const input_attributes[] = {
    &name_attribute, &physical_attribute, &unique_attribute, &properties_attribute, NULL,
};
static const sysfs_attribute_t id_attributes[] = {
    { "bustype", SYSFS_READ_ONLY, bus_type_show, NULL }, { "vendor", SYSFS_READ_ONLY, vendor_show, NULL },
    { "product", SYSFS_READ_ONLY, product_show, NULL }, { "version", SYSFS_READ_ONLY, version_show, NULL },
};
static const sysfs_attribute_t capability_attributes[] = {
    { "ev", SYSFS_READ_ONLY, event_types_show, NULL }, { "key", SYSFS_READ_ONLY, keys_show, NULL },
    { "rel", SYSFS_READ_ONLY, relative_show, NULL }, { "abs", SYSFS_READ_ONLY, absolute_show, NULL },
};

static void bitmap_variable(text_t *environment, const char *key, const void *bits, int byte_count) {
    text_append(environment, key);
    bitmap_append(environment, bits, byte_count);
    text_append(environment, "\n");
}

/* input_dev_uevent: what udev's input_id builtin and libinput read. */
static void input_uevent(const device_t *object, text_t *environment) {
    if (object->device_number) return;   /* eventN only carries MAJOR, MINOR and DEVNAME */
    const evdev_device_t *device = input_of(object);
    text_append(environment, "PRODUCT=");
    const uint16_t identifiers[] = { device->id.bus_type, device->id.vendor, device->id.product, device->id.version };
    for (unsigned index = 0; index < 4; index++) {
        if (index) text_append(environment, "/");
        text_append_hex_short(environment, identifiers[index], 0);
    }
    text_append(environment, "\nNAME=\"");
    text_append(environment, device->name);
    text_append(environment, "\"\nPROP=0\n");
    bitmap_variable(environment, "EV=", &device->event_types, sizeof(device->event_types));
    if (device->event_types & (1u << EV_KEY)) bitmap_variable(environment, "KEY=", device->keys, EVDEV_KEY_BYTES);
    if (device->event_types & (1u << EV_REL))
        bitmap_variable(environment, "REL=", &device->relative_axes, sizeof(device->relative_axes));
    if (device->event_types & (1u << EV_ABS))
        bitmap_variable(environment, "ABS=", &device->absolute_axes, sizeof(device->absolute_axes));
}

static const device_class_t input_class = { .name = "input", .node_directory = "input", .uevent = input_uevent };

static void attribute_directory_add(device_t *device, const char *name, const sysfs_attribute_t *attributes) {
    vnode_t *directory = sysfs_directory_child(device->sysfs_directory, name);
    for (unsigned index = 0; index < 4; index++) sysfs_attribute_add(directory, &attributes[index], device, &device->bindings);
}

/* Linux layout: <bus device>/input/inputN/eventN, eventN being the class device with the node's number. */
static void class_devices_add(evdev_device_t *device, const char *node) {
    text_t input_name = TEXT_INITIALIZER(device->input_device.name);
    text_append(&input_name, "input");
    text_append_decimal(&input_name, (uint64_t)device->number);
    device->input_device.parent = device_probing();
    device->input_device.class = &input_class;
    device->input_device.attributes = input_attributes;
    text_t event_name = TEXT_INITIALIZER(device->event_device.name);
    text_append(&event_name, node);
    device->event_device.parent = &device->input_device;
    device->event_device.class = &input_class;
    device->event_device.device_number = device->vnode->represented_device;
    if (!device_add(&device->input_device) || !device_add(&device->event_device)) {
        serial_puts("[evdev] /sys/class/input entries not created\n");
        return;
    }
    attribute_directory_add(&device->input_device, "id", id_attributes);
    attribute_directory_add(&device->input_device, "capabilities", capability_attributes);
}

int evdev_register(evdev_device_t *device) {
    vnode_t *input_directory;
    int number = number_claim();
    if (number < 0) { kfree(device); return -1; }
    if (vfs_lookup("/dev/input", &input_directory) != 0) {
        number_release(number);
        kfree(device);
        return -1;
    }
    char name[12];
    node_name(name, number);
    device->vnode = ramfs_set_access(ramfs_create_node(input_directory, name, VFS_TYPE_CHR, &evdev_operations, device),
                                     DEVICE_GROUP_MODE, DEVICE_GROUP_INPUT);
    vnode_release(input_directory);
    if (!device->vnode) {
        number_release(number);
        kfree(device);
        return -1;
    }
    device->number = number;
    device->vnode->represented_device = vfs_device_encode(INPUT_MAJOR, EVDEV_MINOR_BASE + (uint32_t)number);
    log_device(device, name);
    class_devices_add(device, name);
    return 0;
}

void evdev_unregister(evdev_device_t *device) {
    if (!device->vnode) { kfree(device); return; }   /* never registered */
    char path[24] = "/dev/input/";
    node_name(path + 11, device->number);
    device->gone = 1;
    device_remove(&device->input_device);
    linux_wait_queue_wake_deferred(&device->queue, POLLERR | POLLHUP);
    serial_puts("[evdev] ");
    serial_puts(path);
    serial_puts(" removed\n");
    vfs_unlink(path, 0);   /* the device is freed with the node's last reference, maybe right here */
}
