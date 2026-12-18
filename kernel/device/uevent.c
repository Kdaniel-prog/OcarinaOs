/* kernel/device/uevent.c — kernel uevents over NETLINK_KOBJECT_UEVENT, as Linux kobject_uevent_env builds them (see docs/drivers/driver-model.md). */
#include "device.h"
#include "compatibility/linux/network/socket.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define UEVENT_BUFFER_SIZE 2048   /* Linux UEVENT_BUFFER_SIZE */
#define EINVAL 22

static uint64_t uevent_sequence_number;
static int      kernel_object;    /* /sys/kernel attributes' object */

static const char *const action_names[] = { "add", "remove", "change", "move", "online", "offline", "bind", "unbind" };

static const char *subsystem_of(const device_t *device) {
    return device->bus ? device->bus->name : device->class ? device->class->name : NULL;
}

/* "ACTION@DEVPATH" then NUL-separated KEY=value pairs: ACTION, DEVPATH, SUBSYSTEM, the device's uevent lines, SEQNUM. */
static uint32_t message_build(const device_t *device, device_action_t action, char *buffer, const char *extra) {
    text_t text = { buffer, 0, UEVENT_BUFFER_SIZE, 0 };
    char path[SYSFS_PATH_MAX];
    text_t path_text = TEXT_INITIALIZER(path);
    device_sysfs_path(device, &path_text);
    const char *device_path = path + sizeof("/sys") - 1;
    text_append(&text, action_names[action]);
    text_append(&text, "@");
    text_append(&text, device_path);
    text_append(&text, "\nACTION=");
    text_append(&text, action_names[action]);
    text_append(&text, "\nDEVPATH=");
    text_append(&text, device_path);
    text_append(&text, "\nSUBSYSTEM=");
    text_append(&text, subsystem_of(device));
    text_append(&text, "\n");
    device_uevent_environment(device, &text);
    if (extra) {
        text_append(&text, extra);
        text_append(&text, "\n");
    }
    text_append(&text, "SEQNUM=");
    text_append_decimal(&text, ++uevent_sequence_number);
    text_append(&text, "\n");
    if (text.truncated || path_text.truncated) return 0;
    for (uint32_t index = 0; index < text.length; index++)
        if (buffer[index] == '\n') buffer[index] = '\0';
    return text.length;
}

/* Devices without a bus or class send nothing, as Linux's dev_uevent_filter decides. */
void device_uevent_send(const device_t *device, device_action_t action) {
    device_uevent_send_extra(device, action, NULL);
}

void device_uevent_send_extra(const device_t *device, device_action_t action, const char *extra) {
    if (!subsystem_of(device)) return;
    char *buffer = kmalloc(UEVENT_BUFFER_SIZE);
    if (!buffer) return;
    uint32_t length = message_build(device, action, buffer, extra);
    if (length) netlink_kobject_uevent_broadcast(buffer, length);
    kfree(buffer);
}

/* A write to a uevent file sends a synthetic event (udevadm trigger writes "add" or "change"). */
int device_uevent_store(void *object, const char *buffer, uint64_t length) {
    if (length && buffer[length - 1] == '\n') length--;
    for (unsigned action = 0; action < sizeof(action_names) / sizeof(action_names[0]); action++) {
        const char *name = action_names[action];
        uint64_t index = 0;
        while (index < length && name[index] && buffer[index] == name[index]) index++;
        if (index == length && !name[index]) { device_uevent_send(object, (device_action_t)action); return 0; }
    }
    return -EINVAL;
}

static int sequence_number_show(void *object, text_t *text) {
    (void)object;
    text_append_decimal(text, uevent_sequence_number);
    text_append(text, "\n");
    return 0;
}

static const sysfs_attribute_t sequence_number_attribute = { "uevent_seqnum", SYSFS_READ_ONLY, sequence_number_show, NULL };

void device_uevent_initialize(void) {
    static sysfs_binding_t *bindings;
    sysfs_attribute_add(sysfs_directory("kernel"), &sequence_number_attribute, &kernel_object, &bindings);
}
