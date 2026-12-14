/* kernel/device/device.c — device tree, bus and driver registration, binding, hot-plug and power order (see docs/drivers/driver-model.md). */
#include "device.h"
#include "sched/sched.h"
#include "platform/serial.h"
#include <stddef.h>

#define ENODEV 19
#define DEVICE_NUMBER_TEXT_LENGTH 24

/* Appends node to a doubly linked list given by its first/last pointers and the link field names. */
#define LIST_APPEND(first, last, node, next, previous) do { \
        (node)->previous = (last); (node)->next = NULL;           \
        if (last) (last)->next = (node); else (first) = (node);   \
        (last) = (node);                                          \
    } while (0)
#define LIST_REMOVE(first, last, node, next, previous) do {                   \
        if ((node)->previous) (node)->previous->next = (node)->next; else (first) = (node)->next; \
        if ((node)->next) (node)->next->previous = (node)->previous; else (last) = (node)->previous; \
        (node)->next = (node)->previous = NULL;                                \
    } while (0)

static device_t *power_first, *power_last;   /* registration order: parents before children (Linux dpm_list) */

/* Hot-plug, binding and power transitions exclude each other; recursive for the owner, since probe adds child devices. */
static thread_t    *hotplug_owner;
static uint32_t     hotplug_depth;
static wait_queue_t hotplug_waiters = WAIT_QUEUE_INITIALIZER;

static int hotplug_free(void *context) { (void)context; return hotplug_owner == NULL; }

static void hotplug_lock(void) {
    thread_t *current = sched_current();
    if (hotplug_owner != current) {
        wait_queue_wait(&hotplug_waiters, hotplug_free, NULL);
        hotplug_owner = current;
    }
    hotplug_depth++;
}

static void hotplug_unlock(void) {
    if (--hotplug_depth) return;
    hotplug_owner = NULL;
    wait_queue_wake_all(&hotplug_waiters);
}

/* ── Paths and uevent text ───────────────────────────────────────────── */

static int class_glue_directory_needed(const device_t *device) {
    return device->class && device->parent && !device->parent->class;
}

void device_sysfs_path(const device_t *device, text_t *path) {
    if (device->parent) device_sysfs_path(device->parent, path);
    else text_append(path, "/sys/devices");
    if (!device->parent && device->class) { text_append(path, "/virtual/"); text_append(path, device->class->name); }
    if (class_glue_directory_needed(device)) { text_append(path, "/"); text_append(path, device->class->name); }
    text_append(path, "/");
    text_append(path, device->name);
}

static void device_number_text(const device_t *device, text_t *text) {
    text_append_decimal(text, vfs_device_major(device->device_number));
    text_append(text, ":");
    text_append_decimal(text, vfs_device_minor(device->device_number));
}

/* The variables of Linux dev_uevent in its order, then the bus's and the class's; one "KEY=value\n" per line. */
void device_uevent_environment(const device_t *device, text_t *environment) {
    if (device->device_number) {
        text_append(environment, "MAJOR=");
        text_append_decimal(environment, vfs_device_major(device->device_number));
        text_append(environment, "\nMINOR=");
        text_append_decimal(environment, vfs_device_minor(device->device_number));
        text_append(environment, "\nDEVNAME=");
        if (device->class && device->class->node_directory) {
            text_append(environment, device->class->node_directory);
            text_append(environment, "/");
        }
        text_append(environment, device->name);
        text_append(environment, "\n");
    }
    if (device->type_name) { text_append(environment, "DEVTYPE="); text_append(environment, device->type_name); text_append(environment, "\n"); }
    if (device->driver) { text_append(environment, "DRIVER="); text_append(environment, device->driver->name); text_append(environment, "\n"); }
    if (device->bus && device->bus->uevent) device->bus->uevent(device, environment);
    if (device->class && device->class->uevent) device->class->uevent(device, environment);
}

static int uevent_show(void *object, text_t *text) {
    device_uevent_environment(object, text);
    return 0;
}

static int device_number_show(void *object, text_t *text) {
    device_number_text(object, text);
    text_append(text, "\n");
    return 0;
}

static const device_attribute_t uevent_attribute = { "uevent", SYSFS_READ_WRITE, uevent_show, device_uevent_store };
static const device_attribute_t device_number_attribute = { "dev", SYSFS_READ_ONLY, device_number_show, NULL };

/* ── sysfs ───────────────────────────────────────────────────────────── */

static vnode_t *parent_directory(const device_t *device) {
    if (!device->parent) return device->class ? sysfs_directory_child(sysfs_directory("devices/virtual"), device->class->name)
                                              : sysfs_directory("devices");
    if (class_glue_directory_needed(device)) return sysfs_directory_child(device->parent->sysfs_directory, device->class->name);
    return device->parent->sysfs_directory;
}

static int attributes_add(device_t *device, const device_attribute_t *const *attributes) {
    for (; attributes && *attributes; attributes++)
        if (!sysfs_attribute_add(device->sysfs_directory, *attributes, device, &device->bindings)) return 0;
    return 1;
}

static void device_number_directory_path(const device_t *device, text_t *path) {
    text_append(path, device->class->block_devices ? "dev/block" : "dev/char");
}

static int subsystem_links_add(device_t *device, const char *path) {
    char target[SYSFS_PATH_MAX], directory_path[SYSFS_PATH_MAX];
    text_t target_text = TEXT_INITIALIZER(target);
    text_append(&target_text, device->bus ? "/sys/bus/" : "/sys/class/");
    text_append(&target_text, device->bus ? device->bus->name : device->class->name);
    if (!sysfs_link_add(device->sysfs_directory, path, "subsystem", target)) return 0;
    text_t directory_text = TEXT_INITIALIZER(directory_path);
    text_append(&directory_text, target);
    text_append(&directory_text, device->bus ? "/devices" : "");
    vnode_t *listing = device->bus ? device->bus->devices_directory : sysfs_directory(target + sizeof("/sys/") - 1);
    return sysfs_link_add(listing, directory_path, device->name, path);
}

static int device_number_link_add(device_t *device, const char *path) {
    char number[DEVICE_NUMBER_TEXT_LENGTH], directory_path[SYSFS_PATH_MAX];
    text_t number_text = TEXT_INITIALIZER(number);
    device_number_text(device, &number_text);
    text_t directory_text = TEXT_INITIALIZER(directory_path);
    text_append(&directory_text, "/sys/");
    device_number_directory_path(device, &directory_text);
    return sysfs_link_add(sysfs_directory(directory_path + sizeof("/sys/") - 1), directory_path, number, path);
}

static int device_sysfs_add(device_t *device) {
    char path[SYSFS_PATH_MAX];
    text_t path_text = TEXT_INITIALIZER(path);
    device_sysfs_path(device, &path_text);
    device->sysfs_directory = sysfs_directory_create(parent_directory(device), device->name);
    if (!device->sysfs_directory || path_text.truncated) return 0;
    if (!sysfs_attribute_add(device->sysfs_directory, &uevent_attribute, device, &device->bindings)) return 0;
    if (device->bus && !attributes_add(device, device->bus->device_attributes)) return 0;
    if (device->class && !attributes_add(device, device->class->device_attributes)) return 0;
    if (!attributes_add(device, device->attributes)) return 0;
    if ((device->bus || device->class) && !subsystem_links_add(device, path)) return 0;
    if (device->class && device->parent) {
        char parent_path[SYSFS_PATH_MAX];
        text_t parent_text = TEXT_INITIALIZER(parent_path);
        device_sysfs_path(device->parent, &parent_text);
        if (!sysfs_link_add(device->sysfs_directory, path, "device", parent_path)) return 0;
    }
    if (!device->device_number || !device->class) return 1;
    return sysfs_attribute_add(device->sysfs_directory, &device_number_attribute, device, &device->bindings) &&
           device_number_link_add(device, path);
}

static void device_sysfs_remove(device_t *device) {
    sysfs_bindings_detach(&device->bindings);
    if (device->bus) sysfs_remove(device->bus->devices_directory, device->name);
    if (device->class) sysfs_remove(sysfs_directory_child(sysfs_directory("class"), device->class->name), device->name);
    if (device->class && device->device_number) {
        char number[DEVICE_NUMBER_TEXT_LENGTH], directory_path[SYSFS_PATH_MAX];
        text_t number_text = TEXT_INITIALIZER(number), directory_text = TEXT_INITIALIZER(directory_path);
        device_number_text(device, &number_text);
        device_number_directory_path(device, &directory_text);
        sysfs_remove(sysfs_directory(directory_path), number);
    }
    sysfs_remove(parent_directory(device), device->name);
    device->sysfs_directory = NULL;
}

/* ── Binding ─────────────────────────────────────────────────────────── */

static int driver_links_add(device_t *device) {
    char device_path[SYSFS_PATH_MAX], driver_path[SYSFS_PATH_MAX];
    text_t device_text = TEXT_INITIALIZER(device_path), driver_text = TEXT_INITIALIZER(driver_path);
    device_sysfs_path(device, &device_text);
    text_append(&driver_text, "/sys/bus/");
    text_append(&driver_text, device->bus->name);
    text_append(&driver_text, "/drivers/");
    text_append(&driver_text, device->driver->name);
    return sysfs_link_add(device->sysfs_directory, device_path, "driver", driver_path) &&
           sysfs_link_add(device->driver->sysfs_directory, driver_path, device->name, device_path);
}

static device_t *probing;

device_t *device_probing(void) { return hotplug_owner == sched_current() ? probing : NULL; }

static int device_bind(device_t *device, device_driver_t *driver, const void *match) {
    device->driver = driver;
    device->match = match;
    device_t *outer = probing;
    probing = device;
    int result = driver->probe(device);
    probing = outer;
    if (result < 0) {
        if (result != -ENODEV) {
            serial_puts("[device] "); serial_puts(device->name); serial_puts(": driver "); serial_puts(driver->name);
            serial_puts(" failed to attach (-"); serial_put_decimal((uint64_t)-result); serial_puts(")\n");
        }
        device->driver = NULL;
        device->match = NULL;
        device->driver_data = NULL;
        return 0;
    }
    if (!driver_links_add(device)) serial_puts("[device] driver links not created\n");
    device_uevent_send(device, DEVICE_ACTION_BIND);
    return 1;
}

static void device_unbind(device_t *device) {
    if (!device->driver) return;
    if (device->driver->remove) device->driver->remove(device);
    sysfs_remove(device->sysfs_directory, "driver");
    sysfs_remove(device->driver->sysfs_directory, device->name);
    device->driver = NULL;
    device->match = NULL;
    device->driver_data = NULL;
    device_uevent_send(device, DEVICE_ACTION_UNBIND);
}

static void device_attach(device_t *device) {
    for (device_driver_t *driver = device->bus->first_driver; driver && !device->driver; driver = driver->bus_next) {
        const void *match = device->bus->match(device, driver);
        if (match) device_bind(device, driver, match);
    }
}

int bus_register(bus_type_t *bus) {
    vnode_t *directory = sysfs_directory_child(sysfs_directory("bus"), bus->name);
    bus->devices_directory = sysfs_directory_child(directory, "devices");
    bus->drivers_directory = sysfs_directory_child(directory, "drivers");
    return bus->devices_directory && bus->drivers_directory;
}

int driver_register(device_driver_t *driver) {
    hotplug_lock();
    driver->sysfs_directory = sysfs_directory_child(driver->bus->drivers_directory, driver->name);
    driver->bus_next = driver->bus->first_driver;
    driver->bus->first_driver = driver;
    for (device_t *device = driver->bus->first_device; device; device = device->bus_next) {
        const void *match = device->driver ? NULL : driver->bus->match(device, driver);
        if (match) device_bind(device, driver, match);
    }
    hotplug_unlock();
    return driver->sysfs_directory != NULL;
}

/* ── Device lifetime ─────────────────────────────────────────────────── */

void device_retain(device_t *device) { device->reference_count++; }

void device_release(device_t *device) {
    if (--device->reference_count == 0 && device->release) device->release(device);
}

int device_add(device_t *device) {
    hotplug_lock();
    device->reference_count++;
    device->registered = 1;
    if (device->parent) {
        device_retain(device->parent);
        LIST_APPEND(device->parent->first_child, device->parent->last_child, device, next_sibling, previous_sibling);
    }
    LIST_APPEND(power_first, power_last, device, power_next, power_previous);
    if (device->bus) LIST_APPEND(device->bus->first_device, device->bus->last_device, device, bus_next, bus_previous);
    int created = device_sysfs_add(device);
    if (!created) serial_puts("[device] sysfs entries not created\n");
    device_uevent_send(device, DEVICE_ACTION_ADD);
    if (device->bus && device->bus->match) device_attach(device);
    hotplug_unlock();
    return created;
}

void device_remove(device_t *device) {
    if (!device->registered) return;
    hotplug_lock();
    while (device->last_child) device_remove(device->last_child);
    device_unbind(device);
    device_uevent_send(device, DEVICE_ACTION_REMOVE);
    device_sysfs_remove(device);
    if (device->bus) LIST_REMOVE(device->bus->first_device, device->bus->last_device, device, bus_next, bus_previous);
    LIST_REMOVE(power_first, power_last, device, power_next, power_previous);
    device_t *parent = device->parent;
    if (parent) LIST_REMOVE(parent->first_child, parent->last_child, device, next_sibling, previous_sibling);
    device->registered = 0;
    hotplug_unlock();
    device_release(device);
    if (parent) device_release(parent);
}

/* ── Power ───────────────────────────────────────────────────────────── */

static int device_suspend(device_t *device) {
    const device_power_operations_t *driver_power = device->driver ? device->driver->power : NULL;
    int result = driver_power && driver_power->suspend ? driver_power->suspend(device) : 0;
    if (result < 0) return result;
    if (device->bus && device->bus->power && (result = device->bus->power->suspend(device)) < 0) {
        if (driver_power && driver_power->resume) driver_power->resume(device);
        return result;
    }
    device->suspended = 1;
    return 0;
}

static void device_resume(device_t *device) {
    if (!device->suspended) return;
    const device_power_operations_t *driver_power = device->driver ? device->driver->power : NULL;
    if (device->bus && device->bus->power) device->bus->power->resume(device);
    if (driver_power && driver_power->resume && driver_power->resume(device) < 0) {
        serial_puts("[PM] resume failed: ");
        serial_puts(device->name);
        serial_puts("\n");
    }
    device->suspended = 0;
}

void device_shutdown_all(void) {
    hotplug_lock();
    uint32_t stopped = 0;
    for (device_t *device = power_last; device; device = device->power_previous) {
        if (!device->driver) continue;
        if (device->driver->shutdown) { device->driver->shutdown(device); stopped++; }
        if (device->bus && device->bus->shutdown) device->bus->shutdown(device);
    }
    hotplug_unlock();
    serial_puts("[device] shutdown hooks ran for ");
    serial_put_decimal(stopped);
    serial_puts(" devices\n");
}

int device_power_debug_cycle(void) {
    hotplug_lock();
    int result = 0;
    for (device_t *device = power_last; device && result == 0; device = device->power_previous) {
        result = device_suspend(device);
        if (result < 0) { serial_puts("[PM] suspend failed: "); serial_puts(device->name); serial_puts("\n"); }
    }
    if (result == 0) serial_puts("[PM] devices suspended\n");
    for (device_t *device = power_first; device; device = device->power_next) device_resume(device);
    serial_puts("[PM] devices resumed\n");
    hotplug_unlock();
    return result;
}
