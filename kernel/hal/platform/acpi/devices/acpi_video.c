/* kernel/hal/platform/acpi/devices/acpi_video.c — ACPI video outputs with brightness control: /sys/class/backlight/acpi_videoN and the brightness keys (see docs/drivers/platform.md). */
#include "hal/platform/acpi/acpi_bus.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/serial.h"
#include "drivers/input/evdev/evdev.h"
#include "compatibility/linux/linux_uapi.h"
#include "vfs/pseudo_filesystems/sysfs/sysfs.h"
#include "lib/locks/sleep_lock.h"
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

#define VIDEO_OUTPUT_MAXIMUM      4
#define BRIGHTNESS_LEVEL_MAXIMUM  102    /* two defaults and up to 100 levels, like Linux */
#define BRIGHTNESS_DEFAULTS       2      /* _BCL starts with the levels for AC and for battery power */
#define NOTIFY_BRIGHTNESS_UP      0x86
#define NOTIFY_BRIGHTNESS_DOWN    0x87
#define KEY_BRIGHTNESSDOWN        224
#define KEY_BRIGHTNESSUP          225
#define BUS_HOST                  0x19

typedef struct {
    device_t              device;
    uacpi_namespace_node *node;
    uint8_t               levels[BRIGHTNESS_LEVEL_MAXIMUM];   /* ascending, without the two defaults */
    uint32_t              level_count;
    uint32_t              brightness;                         /* index into levels, written under lock */
    sleep_lock_t          lock;                               /* _BCM and brightness change together (store, resume) */
    char                  name[16];
} acpi_video_t;

static acpi_video_t outputs[VIDEO_OUTPUT_MAXIMUM];
static uint32_t output_count;
static evdev_device_t *video_keys;
static sleep_lock_t class_devices_lock = SLEEP_LOCK_INITIALIZER;   /* native_backlight and output_count change together */
static int native_backlight;   /* a GPU driver registered the panel's own backlight */

/* Reads _BCL into ascending, distinct levels; 0 when the output has no usable list. */
static int levels_read(acpi_video_t *output) {
    uacpi_object *result;
    if (uacpi_eval_simple_package(output->node, "_BCL", &result) != UACPI_STATUS_OK) return 0;
    uacpi_object_array list;
    if (uacpi_object_get_package(result, &list) == UACPI_STATUS_OK) {
        for (uacpi_size entry = BRIGHTNESS_DEFAULTS; entry < list.count && output->level_count < BRIGHTNESS_LEVEL_MAXIMUM; entry++) {
            uint64_t level;
            if (uacpi_object_get_integer(list.objects[entry], &level) != UACPI_STATUS_OK || level > 100) continue;
            uint32_t position = 0;
            while (position < output->level_count && output->levels[position] < level) position++;
            if (position < output->level_count && output->levels[position] == level) continue;
            for (uint32_t move = output->level_count; move > position; move--) output->levels[move] = output->levels[move - 1];
            output->levels[position] = (uint8_t)level;
            output->level_count++;
        }
    }
    uacpi_object_unref(result);
    return output->level_count > 0;
}

static int level_set(const acpi_video_t *output, uint32_t index) {
    uacpi_object *level = uacpi_object_create_integer(output->levels[index]);
    if (!level) return -ENOMEM;
    uacpi_object_array arguments = { &level, 1 };
    uacpi_status status = uacpi_eval(output->node, "_BCM", &arguments, NULL);
    uacpi_object_unref(level);
    return status == UACPI_STATUS_OK ? 0 : -EIO;
}

/* The index of the level _BQC reports, or the closest one below it. */
static uint32_t brightness_query(const acpi_video_t *output) {
    uint64_t level;
    if (uacpi_eval_simple_integer(output->node, "_BQC", &level) != UACPI_STATUS_OK) return output->brightness;
    uint32_t index = 0;
    while (index + 1 < output->level_count && output->levels[index + 1] <= level) index++;
    return index;
}

static int brightness_show(void *object, text_t *text) {
    return text_append_decimal_line(text, __atomic_load_n(&((const acpi_video_t *)object)->brightness, __ATOMIC_ACQUIRE));
}

static int actual_brightness_show(void *object, text_t *text) {
    return text_append_decimal_line(text, brightness_query(object));
}

static int maximum_show(void *object, text_t *text) {
    return text_append_decimal_line(text, ((const acpi_video_t *)object)->level_count - 1);
}

static int type_show(void *object, text_t *text) {
    (void)object;
    text_append(text, "firmware\n");
    return 0;
}

static int brightness_store(void *object, const char *buffer, uint64_t length) {
    acpi_video_t *output = object;
    uint64_t index;
    if (!text_parse_decimal(buffer, length, &index) || index >= output->level_count) return -EINVAL;
    sleep_lock_acquire(&output->lock);
    int result = level_set(output, (uint32_t)index);
    if (result == 0) __atomic_store_n(&output->brightness, (uint32_t)index, __ATOMIC_RELEASE);
    sleep_lock_release(&output->lock);
    return result;
}

static const sysfs_attribute_t brightness_attribute = { "brightness", SYSFS_READ_WRITE, brightness_show, brightness_store };
static const sysfs_attribute_t actual_attribute = { "actual_brightness", SYSFS_READ_ONLY, actual_brightness_show, NULL };
static const sysfs_attribute_t maximum_attribute = { "max_brightness", SYSFS_READ_ONLY, maximum_show, NULL };
static const sysfs_attribute_t type_attribute = { "type", SYSFS_READ_ONLY, type_show, NULL };
static const device_class_t backlight_class = { .name = "backlight" };

static void keys_create(void) {
    if (video_keys) return;
    evdev_device_t *input = evdev_create("Video Bus", BUS_HOST, 0, 0);
    if (!input) return;
    evdev_set_capability(input, EV_KEY, KEY_BRIGHTNESSUP);
    evdev_set_capability(input, EV_KEY, KEY_BRIGHTNESSDOWN);
    if (evdev_register(input) == 0) video_keys = input;
}

static void key_press(uint16_t key) {
    evdev_emit(video_keys, EV_KEY, key, 1);
    evdev_emit(video_keys, EV_SYN, SYN_REPORT, 0);
    evdev_emit(video_keys, EV_KEY, key, 0);
    evdev_emit(video_keys, EV_SYN, SYN_REPORT, 0);
}

/* Notify handlers run on the ACPI thread; user space moves the brightness, like Linux with brightness_switch_enabled off. */
static uacpi_status video_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value) {
    (void)context; (void)node;
    if (!video_keys) return UACPI_STATUS_OK;
    if (value == NOTIFY_BRIGHTNESS_UP) key_press(KEY_BRIGHTNESSUP);
    if (value == NOTIFY_BRIGHTNESS_DOWN) key_press(KEY_BRIGHTNESSDOWN);
    return UACPI_STATUS_OK;
}

/* /sys/class/backlight/acpi_videoN; 0 when the device model has no room. */
static int class_device_add(acpi_video_t *output, device_t *model_device) {
    text_t name = TEXT_INITIALIZER(output->device.name);
    text_append(&name, "acpi_video");
    text_append_decimal(&name, output_count);
    output->device.parent = model_device;
    output->device.class = &backlight_class;
    if (!device_add(&output->device)) return 0;
    vnode_t *directory = output->device.sysfs_directory;
    sysfs_attribute_add(directory, &type_attribute, output, &output->device.bindings);
    sysfs_attribute_add(directory, &maximum_attribute, output, &output->device.bindings);
    sysfs_attribute_add(directory, &brightness_attribute, output, &output->device.bindings);
    sysfs_attribute_add(directory, &actual_attribute, output, &output->device.bindings);
    return 1;
}

static int video_probe(device_t *model_device) {
    sleep_lock_acquire(&class_devices_lock);
    acpi_video_t *output = output_count < VIDEO_OUTPUT_MAXIMUM ? &outputs[output_count] : NULL;
    int error = output ? 0 : -ENOSPC;
    if (output) {
        output->node = acpi_bus_node(model_device);
        output->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
        if (!levels_read(output)) error = -ENODEV;
        else if (!native_backlight && !class_device_add(output, model_device)) error = -ENOMEM;
    }
    if (!error) output_count++;
    sleep_lock_release(&class_devices_lock);
    if (error) return error;
    output->brightness = brightness_query(output);
    keys_create();
    uacpi_install_notify_handler(output->node, video_notify, output);
    model_device->driver_data = output;
    serial_puts("[ACPI] backlight ");
    serial_puts(output->device.name);
    serial_puts(": ");
    serial_put_decimal(output->level_count);
    serial_puts(" levels\n");
    return 0;
}

/* The firmware may reset the panel in S3 and S4: put the last brightness back. */
static int video_resume(device_t *model_device) {
    acpi_video_t *output = model_device->driver_data;
    sleep_lock_acquire(&output->lock);
    int result = level_set(output, output->brightness);
    sleep_lock_release(&output->lock);
    return result;
}

static const device_power_operations_t video_power = { .resume = video_resume };
static const char *const video_identifiers[] = { "LNXVIDEO", NULL };
static device_driver_t video_driver = { .name = "video", .bus = &acpi_bus_type, .identifiers = video_identifiers, .probe = video_probe, .power = &video_power };

void acpi_video_initialize(void) { driver_register(&video_driver); }

/* Linux's video_detect picks the native backlight on current firmware: the ACPI ones leave sysfs, their keys stay. */
void acpi_video_native_backlight_registered(void) {
    sleep_lock_acquire(&class_devices_lock);
    uint32_t count = native_backlight ? 0 : output_count;   // a second native backlight finds them gone
    native_backlight = 1;
    sleep_lock_release(&class_devices_lock);
    for (uint32_t index = 0; index < count; index++) device_remove(&outputs[index].device);   // takes the hot-plug lock
}
