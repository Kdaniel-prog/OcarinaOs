/* kernel/hal/platform/acpi/acpi_bus.c — the acpi bus in the driver model: namespace devices with a _HID, matched on IDs (drivers/acpi/scan.c names). */
#include "acpi_bus.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"
#include <uacpi/namespace.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

#define ACPI_STACK_DEPTH     64
#define ACPI_HID_LENGTH      16
#define NODE_BUCKETS         64      /* namespace nodes to devices */
#define HID_BUCKETS          64      /* distinct _HID values: one instance counter each */
#define FNV_OFFSET_BASIS     0xCBF29CE484222325ull
#define FNV_PRIME            0x100000001B3ull

typedef struct acpi_device {
    device_t              device;
    uacpi_namespace_node *node;
    char                  hid[ACPI_HID_LENGTH];
    struct acpi_device   *node_next;   /* chain in node_buckets */
} acpi_device_t;

typedef struct hid_counter {
    char                hid[ACPI_HID_LENGTH];
    uint32_t            next_instance;
    struct hid_counter *next;
} hid_counter_t;

typedef struct {
    device_t *parents[ACPI_STACK_DEPTH];
    uint32_t  depth;
} acpi_walk_t;

static hid_counter_t *hid_buckets[HID_BUCKETS];
static acpi_device_t *node_buckets[NODE_BUCKETS];
static device_t       system_root;   /* LNXSYSTM:00, the namespace root */

static const acpi_device_t *acpi_device_of(const device_t *device) { return (const acpi_device_t *)device; }

/* "acpi:<HID>:<CID>:...:" as Linux create_pnp_modalias writes it. */
static void modalias(const acpi_device_t *device, text_t *text) {
    text_append(text, "acpi:");
    text_append(text, device->hid);
    text_append(text, ":");
    uacpi_pnp_id_list *compatible = NULL;
    if (uacpi_eval_cid(device->node, &compatible) != UACPI_STATUS_OK) return;
    for (uint32_t index = 0; index < compatible->num_ids; index++) {
        text_append(text, compatible->ids[index].value);
        text_append(text, ":");
    }
    uacpi_free_pnp_id_list(compatible);
}

static const void *acpi_match(const device_t *device, const device_driver_t *driver) {
    if (device == &system_root) return NULL;
    for (const char *const *identifier = driver->identifiers; *identifier; identifier++)
        if (text_equal(*identifier, acpi_device_of(device)->hid)) return identifier;
    return NULL;
}

static void acpi_uevent(const device_t *device, text_t *environment) {
    if (device == &system_root) return;
    text_append(environment, "MODALIAS=");
    modalias(acpi_device_of(device), environment);
    text_append(environment, "\n");
}

static int hid_show(void *object, text_t *text) {
    text_append(text, acpi_device_of(object)->hid);
    text_append(text, "\n");
    return 0;
}

static int modalias_show(void *object, text_t *text) {
    modalias(acpi_device_of(object), text);
    text_append(text, "\n");
    return 0;
}

static int path_show(void *object, text_t *text) {
    const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(acpi_device_of(object)->node);
    if (!path) return -12;
    text_append(text, path);
    text_append(text, "\n");
    uacpi_free_absolute_path(path);
    return 0;
}

static const device_attribute_t hid_attribute = { "hid", SYSFS_READ_ONLY, hid_show, NULL };
static const device_attribute_t modalias_attribute = { "modalias", SYSFS_READ_ONLY, modalias_show, NULL };
static const device_attribute_t path_attribute = { "path", SYSFS_READ_ONLY, path_show, NULL };
static const device_attribute_t *const acpi_attributes[] = { &hid_attribute, &modalias_attribute, &path_attribute, NULL };

bus_type_t acpi_bus_type = { .name = "acpi", .match = acpi_match, .uevent = acpi_uevent };

static uint32_t hid_instance_next(const char *hid) {
    uint64_t hash = FNV_OFFSET_BASIS;
    for (const char *character = hid; *character; character++) hash = (hash ^ (uint8_t)*character) * FNV_PRIME;
    hid_counter_t **bucket = &hid_buckets[hash % HID_BUCKETS];
    for (hid_counter_t *counter = *bucket; counter; counter = counter->next)
        if (text_equal(counter->hid, hid)) return counter->next_instance++;
    hid_counter_t *counter = kmalloc(sizeof(hid_counter_t));
    if (!counter) return 0;
    text_t copy = TEXT_INITIALIZER(counter->hid);
    text_append(&copy, hid);
    counter->next_instance = 1;
    counter->next = *bucket;
    *bucket = counter;
    return 0;
}

static int has_method(uacpi_namespace_node *node, const char *name) {
    uacpi_namespace_node *method;
    return uacpi_namespace_node_find(node, name, &method) == UACPI_STATUS_OK;
}

/* Thermal zones have no _HID, and neither do display outputs: Linux names their bus devices LNXTHERM and LNXVIDEO (output with _BCL and _BCM). */
static int hid_of(uacpi_namespace_node *node, uacpi_id_string **evaluated, const char **hid) {
    uacpi_object_type type;
    if (uacpi_namespace_node_type(node, &type) == UACPI_STATUS_OK && type == UACPI_OBJECT_THERMAL_ZONE) {
        *hid = "LNXTHERM";
        return 1;
    }
    if (uacpi_eval_hid(node, evaluated) != UACPI_STATUS_OK) {
        *hid = "LNXVIDEO";
        return has_method(node, "_BCL") && has_method(node, "_BCM");
    }
    *hid = (*evaluated)->value;
    return 1;
}

static device_t *acpi_device_add(uacpi_namespace_node *node, device_t *parent) {
    uacpi_id_string *evaluated = NULL;
    const char *hid;
    if (!hid_of(node, &evaluated, &hid)) return NULL;
    acpi_device_t *device = kmalloc(sizeof(acpi_device_t));
    if (device) {
        memset(device, 0, sizeof(acpi_device_t));
        device->node = node;
        text_t hid_text = TEXT_INITIALIZER(device->hid);
        text_append(&hid_text, hid);
        text_t name = TEXT_INITIALIZER(device->device.name);
        text_append(&name, device->hid);
        text_append(&name, ":");
        text_append_hex(&name, hid_instance_next(device->hid), 2, 0);
        device->device.parent = parent;
        device->device.bus = &acpi_bus_type;
        device->device.attributes = acpi_attributes;
        acpi_device_t **bucket = &node_buckets[((uintptr_t)node >> 4) % NODE_BUCKETS];
        device->node_next = *bucket;
        *bucket = device;
        device_add(&device->device);
    }
    if (evaluated) uacpi_free_id_string(evaluated);
    return device ? &device->device : NULL;
}

uacpi_namespace_node *acpi_bus_node(const device_t *device) { return acpi_device_of(device)->node; }

void acpi_bus_modalias(const device_t *device, text_t *text) { modalias(acpi_device_of(device), text); }

device_t *acpi_bus_device(uacpi_namespace_node *node) {
    for (acpi_device_t *device = node_buckets[((uintptr_t)node >> 4) % NODE_BUCKETS]; device; device = device->node_next)
        if (device->node == node) return &device->device;
    return NULL;
}

static uacpi_iteration_decision descend(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    acpi_walk_t *walk = user;
    device_t *parent = walk->parents[walk->depth];
    device_t *added = acpi_device_add(node, parent);
    if (walk->depth + 1 < ACPI_STACK_DEPTH) walk->parents[++walk->depth] = added ? added : parent;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision ascend(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)node; (void)depth;
    acpi_walk_t *walk = user;
    if (walk->depth) walk->depth--;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void acpi_bus_initialize(void) {
    if (!acpi_interpreter_ready()) return;
    if (!bus_register(&acpi_bus_type)) serial_puts("[ACPI] /sys/bus/acpi not created\n");
    text_t name = TEXT_INITIALIZER(system_root.name);
    text_append(&name, "LNXSYSTM:00");
    system_root.bus = &acpi_bus_type;
    device_add(&system_root);
    acpi_walk_t walk = { { &system_root }, 0 };
    uacpi_namespace_for_each_child(uacpi_namespace_root(), descend, ascend, UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_THERMAL_ZONE_BIT, UACPI_MAX_DEPTH_ANY, &walk);
}
