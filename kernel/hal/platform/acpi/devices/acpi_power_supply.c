/* kernel/hal/platform/acpi/devices/acpi_power_supply.c — ACPI batteries (PNP0C0A) and AC adapters (ACPI0003) in /sys/class/power_supply (see docs/drivers/platform.md). */
#include "hal/platform/acpi/acpi_bus.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/platform/cpu_power/cpu_frequency.h"
#include "power/system_power.h"
#include "compatibility/linux/linux_uapi.h"
#include "lib/locks/sleep_lock.h"
#include "sched/timer.h"
#include "vfs/pseudo_filesystems/sysfs/sysfs.h"
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

#define BATTERY_MAXIMUM              4
#define ADAPTER_MAXIMUM              2
#define ACPI_NAME_LENGTH           5        /* four ACPI name characters, trailing '_' cut like Linux acpi_device_bid */
#define INFORMATION_TEXT_LENGTH      32
#define VALUE_UNKNOWN                0xFFFFFFFFu
#define POWER_UNIT_CURRENT           1        /* _BIF/_BIX power unit: 0 = mWh and mW, 1 = mAh and mA */
#define STATE_DISCHARGING            (1u << 0)
#define STATE_CHARGING               (1u << 1)
#define STATE_CRITICAL               (1u << 2)
#define STATE_CHARGE_LIMITING        (1u << 3)
#define NOTIFY_STATUS_CHANGED        0x80
#define NOTIFY_INFORMATION_CHANGED   0x81
#define DISCHARGING_RECHECK_NANOSECONDS (60ull * 1000000000ull)   /* firmware may not notify every change */
#define MICRO_PER_MILLI              1000
#define BIF_FIELDS                   13
#define BIX_FIELDS                   20
#define BIX_REVISION_OFFSET          1        /* _BIX has a revision first, then the _BIF fields plus cycle count and others */
#define BST_FIELDS                   4
#define ATTRIBUTE_SHIFT              8
#define ATTRIBUTE_MASK               0xFFu
#define ATTRIBUTE_PRESENT_KEY        (1ull << 40)   /* keeps battery 0's first attribute from being a NULL object */

/* _BIF field order (ACPI 6.5 section 10.2.2.1); _BIX inserts cycle count and timing fields after design_low. */
enum { INFORMATION_POWER_UNIT, INFORMATION_DESIGN_CAPACITY, INFORMATION_FULL_CHARGE, INFORMATION_TECHNOLOGY,
       INFORMATION_DESIGN_VOLTAGE, INFORMATION_DESIGN_WARNING, INFORMATION_DESIGN_LOW, INFORMATION_INTEGER_COUNT };
enum { BIF_MODEL = 9, BIF_SERIAL, BIF_TYPE, BIF_OEM };
enum { BIX_CYCLE_COUNT = 8, BIX_MODEL = 16, BIX_SERIAL, BIX_TYPE, BIX_OEM };
enum { STATUS_STATE, STATUS_RATE, STATUS_REMAINING, STATUS_VOLTAGE };

typedef enum {
    ATTRIBUTE_STATUS, ATTRIBUTE_PRESENT, ATTRIBUTE_TECHNOLOGY, ATTRIBUTE_CYCLE_COUNT, ATTRIBUTE_VOLTAGE_MINIMUM_DESIGN,
    ATTRIBUTE_VOLTAGE_NOW, ATTRIBUTE_FULL_DESIGN, ATTRIBUTE_FULL, ATTRIBUTE_NOW, ATTRIBUTE_RATE_NOW, ATTRIBUTE_CAPACITY,
    ATTRIBUTE_CAPACITY_LEVEL, ATTRIBUTE_MODEL_NAME, ATTRIBUTE_MANUFACTURER, ATTRIBUTE_SERIAL_NUMBER, ATTRIBUTE_COUNT,
} battery_attribute_t;

typedef struct {
    device_t      device;
    uacpi_namespace_node *node;
    char          name[ACPI_NAME_LENGTH];
    sleep_lock_t  lock;                       // sysfs readers against the ACPI thread's updates
    uint32_t      present;
    uint32_t      information[INFORMATION_INTEGER_COUNT];
    uint32_t      cycle_count;
    char          model[INFORMATION_TEXT_LENGTH];
    char          serial[INFORMATION_TEXT_LENGTH];
    char          type[INFORMATION_TEXT_LENGTH];
    char          manufacturer[INFORMATION_TEXT_LENGTH];
    uint32_t      status[BST_FIELDS];
    int           attributes_created;
    int64_t       logged_percent;             // the serial log shows changes only
    uint32_t      logged_state;
    int           information_stale;
    timer_event_t recheck_timer;
    acpi_work_t   recheck_work;               // the timer fires in interrupt context, the re-read runs on the ACPI thread
    uint32_t      recheck_pending;
} acpi_battery_t;

typedef struct {
    device_t device;
    uacpi_namespace_node *node;
    char     name[ACPI_NAME_LENGTH];
    uint32_t online;
} acpi_adapter_t;

static acpi_battery_t batteries[BATTERY_MAXIMUM];
static int battery_count;
static acpi_adapter_t adapters[ADAPTER_MAXIMUM];
static int adapter_count;

static int battery_attribute_show(void *object, text_t *text);

/* The files differ by the unit the battery reports: energy and power, or charge and current. */
static const sysfs_attribute_t battery_attributes[2][ATTRIBUTE_COUNT] = {
    {
        { "status", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "present", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "technology", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "cycle_count", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "voltage_min_design", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "voltage_now", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "energy_full_design", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "energy_full", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "energy_now", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "power_now", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "capacity", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "capacity_level", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "model_name", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "manufacturer", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "serial_number", SYSFS_READ_ONLY, battery_attribute_show, NULL },
    },
    {
        { "status", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "present", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "technology", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "cycle_count", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "voltage_min_design", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "voltage_now", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "charge_full_design", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "charge_full", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "charge_now", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "current_now", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "capacity", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "capacity_level", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "model_name", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "manufacturer", SYSFS_READ_ONLY, battery_attribute_show, NULL },
        { "serial_number", SYSFS_READ_ONLY, battery_attribute_show, NULL },
    },
};

static int text_equal_ignoring_case(const char *left, const char *right, uint32_t length) {
    for (uint32_t index = 0; index < length; index++) {
        char a = left[index], b = right[index];
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) return 0;
        if (!a) return 1;
    }
    return 1;
}

static void device_name(uacpi_namespace_node *node, char name[ACPI_NAME_LENGTH]) {
    uacpi_object_name object_name = uacpi_namespace_node_name(node);
    int length = 4;
    for (int index = 0; index < 4; index++) name[index] = object_name.text[index];
    while (length > 1 && name[length - 1] == '_') length--;
    name[length] = '\0';
}

/* Linux acpi_battery_is_charged. */
static int battery_is_charged(const acpi_battery_t *battery) {
    uint32_t now = battery->status[STATUS_REMAINING];
    if (battery->status[STATUS_STATE] || now == VALUE_UNKNOWN || now == 0) return 0;
    return battery->information[INFORMATION_FULL_CHARGE] == now || battery->information[INFORMATION_DESIGN_CAPACITY] <= now;
}

static int capacity_valid(uint32_t value) { return value && value != VALUE_UNKNOWN; }

/* Linux power_supply status, technology and capacity_level strings. */
static const char *battery_status_text(const acpi_battery_t *battery) {
    uint32_t state = battery->status[STATUS_STATE];
    if (state & STATE_DISCHARGING) return "Discharging";
    if (state & STATE_CHARGING) return "Charging";
    if (state & STATE_CHARGE_LIMITING) return "Not charging";
    return battery_is_charged(battery) ? "Full" : "Not charging";
}

static const char *battery_technology_text(const acpi_battery_t *battery) {
    if (text_equal_ignoring_case(battery->type, "NiCd", 5)) return "NiCd";
    if (text_equal_ignoring_case(battery->type, "NiMH", 5)) return "NiMH";
    if (text_equal_ignoring_case(battery->type, "LION", 5) || text_equal_ignoring_case(battery->type, "LI-ION", 6)) return "Li-ion";
    if (text_equal_ignoring_case(battery->type, "LiP", 4)) return "Li-poly";
    return "Unknown";
}

static const char *battery_level_text(const acpi_battery_t *battery) {
    uint32_t now = battery->status[STATUS_REMAINING];
    if (battery->status[STATUS_STATE] & STATE_CRITICAL) return "Critical";
    if (now != VALUE_UNKNOWN && now <= battery->information[INFORMATION_DESIGN_WARNING]) return "Low";
    return battery_is_charged(battery) ? "Full" : "Normal";
}

/* Percent of the last full charge (the design capacity for broken batteries), rounded like DIV_ROUND_CLOSEST; -1 when unknown. */
static int64_t battery_capacity_percent(const acpi_battery_t *battery) {
    uint32_t full = battery->information[INFORMATION_FULL_CHARGE];
    if (!capacity_valid(full)) full = battery->information[INFORMATION_DESIGN_CAPACITY];
    uint32_t now = battery->status[STATUS_REMAINING];
    if (!capacity_valid(full) || now == VALUE_UNKNOWN) return -1;
    return (int64_t)(((uint64_t)now * 100 + full / 2) / full);
}

/* ACPI reports milli units; power_supply uses micro units. */
static int64_t micro(uint32_t milli) { return milli == VALUE_UNKNOWN ? -1 : (int64_t)milli * MICRO_PER_MILLI; }

static const char *battery_text_attribute(const acpi_battery_t *battery, battery_attribute_t attribute) {
    switch (attribute) {
    case ATTRIBUTE_STATUS:         return battery_status_text(battery);
    case ATTRIBUTE_TECHNOLOGY:     return battery_technology_text(battery);
    case ATTRIBUTE_CAPACITY_LEVEL: return battery_level_text(battery);
    case ATTRIBUTE_MODEL_NAME:     return battery->model;
    case ATTRIBUTE_MANUFACTURER:   return battery->manufacturer;
    case ATTRIBUTE_SERIAL_NUMBER:  return battery->serial;
    default:                       return NULL;
    }
}

static int64_t battery_number_attribute(const acpi_battery_t *battery, battery_attribute_t attribute) {
    switch (attribute) {
    case ATTRIBUTE_PRESENT:                return battery->present;
    case ATTRIBUTE_CYCLE_COUNT:            return battery->cycle_count == VALUE_UNKNOWN ? 0 : battery->cycle_count;
    case ATTRIBUTE_VOLTAGE_MINIMUM_DESIGN: return micro(battery->information[INFORMATION_DESIGN_VOLTAGE]);
    case ATTRIBUTE_VOLTAGE_NOW:            return micro(battery->status[STATUS_VOLTAGE]);
    case ATTRIBUTE_FULL_DESIGN:            return micro(battery->information[INFORMATION_DESIGN_CAPACITY]);
    case ATTRIBUTE_FULL:                   return micro(battery->information[INFORMATION_FULL_CHARGE]);
    case ATTRIBUTE_NOW:                    return micro(battery->status[STATUS_REMAINING]);
    case ATTRIBUTE_RATE_NOW:               return micro(battery->status[STATUS_RATE]);
    default:                               return battery_capacity_percent(battery);
    }
}

/* object packs the battery index and the attribute. */
static int battery_attribute_show(void *object, text_t *text) {
    uintptr_t key = (uintptr_t)object & ~ATTRIBUTE_PRESENT_KEY;
    acpi_battery_t *battery = &batteries[key >> ATTRIBUTE_SHIFT];
    battery_attribute_t attribute = (battery_attribute_t)(key & ATTRIBUTE_MASK);
    sleep_lock_acquire(&battery->lock);
    const char *value = battery_text_attribute(battery, attribute);
    int64_t number = value ? 0 : battery_number_attribute(battery, attribute);
    if (value) text_append(text, value);
    else if (number >= 0) text_append_signed_decimal(text, number);
    sleep_lock_release(&battery->lock);
    if (!value && number < 0) return -ENODEV;   // Linux: the firmware reported the value unknown
    text_append(text, "\n");
    return 0;
}

static int fixed_text_show(void *object, text_t *text) {
    text_append(text, object);
    text_append(text, "\n");
    return 0;
}

static const sysfs_attribute_t type_attribute = { "type", SYSFS_READ_ONLY, fixed_text_show, NULL };

static void environment_add(text_t *environment, const char *key, const char *value) {
    text_append(environment, "POWER_SUPPLY_");
    text_append(environment, key);
    text_append(environment, "=");
    text_append(environment, value);
    text_append(environment, "\n");
}

static void environment_add_number(text_t *environment, const char *key, int64_t value) {
    text_append(environment, "POWER_SUPPLY_");
    text_append(environment, key);
    text_append(environment, "=");
    text_append_signed_decimal(environment, value);
    text_append(environment, "\n");
}

static int device_is_adapter(const device_t *device) {
    return (const uint8_t *)device >= (const uint8_t *)adapters && (const uint8_t *)device < (const uint8_t *)(adapters + ADAPTER_MAXIMUM);
}

/* The variables UPower reads from a power_supply uevent (Linux power_supply_uevent). */
static void power_supply_uevent(const device_t *device, text_t *environment) {
    environment_add(environment, "NAME", device->name);
    if (device_is_adapter(device)) {
        environment_add(environment, "TYPE", "Mains");
        environment_add_number(environment, "ONLINE", __atomic_load_n(&((const acpi_adapter_t *)device)->online, __ATOMIC_ACQUIRE));
        return;
    }
    acpi_battery_t *battery = (acpi_battery_t *)device;
    environment_add(environment, "TYPE", "Battery");
    sleep_lock_acquire(&battery->lock);
    environment_add(environment, "STATUS", battery_status_text(battery));
    environment_add_number(environment, "PRESENT", battery->present);
    environment_add(environment, "TECHNOLOGY", battery_technology_text(battery));
    int64_t percent = battery_capacity_percent(battery);
    if (percent >= 0) environment_add_number(environment, "CAPACITY", percent);
    environment_add(environment, "CAPACITY_LEVEL", battery_level_text(battery));
    sleep_lock_release(&battery->lock);
}

static const device_class_t power_supply_class = { .name = "power_supply", .uevent = power_supply_uevent };

/* A class device below the ACPI device of the node, as Linux power_supply_register does. */
static int power_supply_register(device_t *device, uacpi_namespace_node *node, const char *name) {
    text_t text = TEXT_INITIALIZER(device->name);
    text_append(&text, name);
    device->parent = acpi_bus_device(node);
    device->class = &power_supply_class;
    return device_add(device);
}

/* Linux registers the power supply once the first _BIF/_BIX says which units it uses. */
static void battery_attributes_create(acpi_battery_t *battery) {
    if (!power_supply_register(&battery->device, battery->node, battery->name)) return;
    vnode_t *directory = battery->device.sysfs_directory;
    sysfs_attribute_add(directory, &type_attribute, "Battery", &battery->device.bindings);
    int unit = battery->information[INFORMATION_POWER_UNIT] == POWER_UNIT_CURRENT;
    uintptr_t index = (uintptr_t)(battery - batteries);
    for (int attribute = 0; attribute < ATTRIBUTE_COUNT; attribute++)
        sysfs_attribute_add(directory, &battery_attributes[unit][attribute], (void *)((index << ATTRIBUTE_SHIFT) | (uintptr_t)attribute | ATTRIBUTE_PRESENT_KEY),
                            &battery->device.bindings);
    battery->attributes_created = 1;
}

static void package_text(uacpi_object_array *fields, uacpi_size index, char *destination) {
    uacpi_data_view view;
    destination[0] = '\0';
    if (index >= fields->count || uacpi_object_get_string_or_buffer(fields->objects[index], &view) != UACPI_STATUS_OK) return;
    uint32_t length = 0;
    while (length < view.length && length + 1 < INFORMATION_TEXT_LENGTH && view.text[length]) { destination[length] = view.text[length]; length++; }
    destination[length] = '\0';
}

static uint32_t package_integer(uacpi_object_array *fields, uacpi_size index) {
    uint64_t value;
    if (index >= fields->count || uacpi_object_get_integer(fields->objects[index], &value) != UACPI_STATUS_OK) return VALUE_UNKNOWN;
    return (uint32_t)value;
}

/* _BIX (ACPI 4.0+) when present, else _BIF, like Linux acpi_battery_get_info. */
static void battery_information_read(acpi_battery_t *battery) {
    uacpi_object *result;
    int extended = uacpi_eval_simple_package(battery->node, "_BIX", &result) == UACPI_STATUS_OK;
    if (!extended && uacpi_eval_simple_package(battery->node, "_BIF", &result) != UACPI_STATUS_OK) return;
    uacpi_object_array fields;
    if (uacpi_object_get_package(result, &fields) == UACPI_STATUS_OK && fields.count >= (extended ? BIX_FIELDS : BIF_FIELDS)) {
        uacpi_size first = extended ? BIX_REVISION_OFFSET : 0;
        for (uacpi_size field = 0; field < INFORMATION_INTEGER_COUNT; field++)
            battery->information[field] = package_integer(&fields, first + field);
        battery->cycle_count = extended ? package_integer(&fields, BIX_CYCLE_COUNT) : VALUE_UNKNOWN;
        package_text(&fields, extended ? BIX_MODEL : BIF_MODEL, battery->model);
        package_text(&fields, extended ? BIX_SERIAL : BIF_SERIAL, battery->serial);
        package_text(&fields, extended ? BIX_TYPE : BIF_TYPE, battery->type);
        package_text(&fields, extended ? BIX_OEM : BIF_OEM, battery->manufacturer);
        battery->information_stale = 0;
    }
    uacpi_object_unref(result);
}

static void battery_status_read(acpi_battery_t *battery) {
    uacpi_object *result;
    if (uacpi_eval_simple_package(battery->node, "_BST", &result) != UACPI_STATUS_OK) return;
    uacpi_object_array fields;
    if (uacpi_object_get_package(result, &fields) == UACPI_STATUS_OK && fields.count >= BST_FIELDS)
        for (uacpi_size field = 0; field < BST_FIELDS; field++) battery->status[field] = package_integer(&fields, field);
    uacpi_object_unref(result);
}

/* Linux sets the _BTP trip point to the warning level, so the firmware notifies when the charge falls below it. */
static void battery_alarm_set(acpi_battery_t *battery) {
    uacpi_object *level = uacpi_object_create_integer(battery->information[INFORMATION_DESIGN_WARNING]);
    if (!level) return;
    uacpi_object_array arguments = { &level, 1 };
    uacpi_eval(battery->node, "_BTP", &arguments, NULL);
    uacpi_object_unref(level);
}

static void battery_log(acpi_battery_t *battery) {
    int64_t percent = battery_capacity_percent(battery);
    uint32_t state = battery->present ? battery->status[STATUS_STATE] : VALUE_UNKNOWN;
    if (percent == battery->logged_percent && state == battery->logged_state) return;
    battery->logged_percent = percent;
    battery->logged_state = state;
    if (battery->attributes_created) device_uevent_send(&battery->device, DEVICE_ACTION_CHANGE);
    serial_puts("[ACPI] battery ");
    serial_puts(battery->name);
    if (!battery->present) { serial_puts(": absent\n"); return; }
    serial_puts(": ");
    if (percent >= 0) { serial_put_decimal((uint64_t)percent); serial_puts("%, "); }
    serial_puts(battery_status_text(battery));
    serial_puts("\n");
}

/* The OS acts at the design low level (ACPI 6.5 section 3.9.4) or when the firmware flags the charge critical. */
static int battery_critical(const acpi_battery_t *battery) {
    uint32_t state = battery->status[STATUS_STATE], now = battery->status[STATUS_REMAINING];
    if (!battery->present || !(state & STATE_DISCHARGING)) return 0;
    return (state & STATE_CRITICAL) || (now != VALUE_UNKNOWN && now <= battery->information[INFORMATION_DESIGN_LOW]);
}

static void battery_update(acpi_battery_t *battery) {
    uint32_t device_status = 0;
    uacpi_eval_sta(battery->node, &device_status);
    sleep_lock_acquire(&battery->lock);
    uint32_t was_present = battery->present;
    battery->present = (device_status & ACPI_STA_RESULT_DEVICE_BATTERY_PRESENT) != 0;
    if (battery->present && (battery->information_stale || !was_present)) {
        battery_information_read(battery);
        battery_alarm_set(battery);
    }
    if (battery->present) battery_status_read(battery);
    int create = battery->present && !battery->attributes_created && !battery->information_stale;
    sleep_lock_release(&battery->lock);
    if (create) battery_attributes_create(battery);
    battery_log(battery);
    if (battery->status[STATUS_STATE] & STATE_DISCHARGING)
        timer_event_arm(&battery->recheck_timer, system_timer_nanoseconds() + DISCHARGING_RECHECK_NANOSECONDS);
    else
        timer_event_cancel(&battery->recheck_timer);
    if (battery_critical(battery)) system_power_orderly_off("battery critically low");
}

static void battery_recheck_work(void *context) {
    acpi_battery_t *battery = context;
    __atomic_store_n(&battery->recheck_pending, 0, __ATOMIC_RELEASE);
    battery_update(battery);
}

static void battery_recheck_expired(timer_event_t *timer) {
    acpi_battery_t *battery = (acpi_battery_t *)((char *)timer - offsetof(acpi_battery_t, recheck_timer));
    if (!__atomic_exchange_n(&battery->recheck_pending, 1, __ATOMIC_ACQ_REL)) acpi_work_schedule(&battery->recheck_work);
}

/* Notify handlers run on the ACPI thread. */
static uacpi_status battery_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value) {
    (void)node;
    acpi_battery_t *battery = context;
    if (value == NOTIFY_INFORMATION_CHANGED) battery->information_stale = 1;
    battery_update(battery);
    return UACPI_STATUS_OK;
}

static int battery_probe(device_t *model_device) {
    if (battery_count == BATTERY_MAXIMUM) return -ENOSPC;
    uacpi_namespace_node *node = acpi_bus_node(model_device);
    acpi_battery_t *battery = &batteries[battery_count++];
    battery->node = node;
    battery->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    battery->information_stale = 1;
    battery->logged_percent = -2;   // never a real value, so the first update logs
    battery->recheck_work = (acpi_work_t){ NULL, battery_recheck_work, battery };
    device_name(node, battery->name);
    timer_event_initialize(&battery->recheck_timer, battery_recheck_expired);
    uacpi_install_notify_handler(node, battery_notify, battery);
    model_device->driver_data = battery;
    battery_update(battery);
    return 0;
}

static int adapter_online_show(void *object, text_t *text) {
    text_append_decimal(text, __atomic_load_n(&((const acpi_adapter_t *)object)->online, __ATOMIC_ACQUIRE));
    text_append(text, "\n");
    return 0;
}

static const sysfs_attribute_t online_attribute = { "online", SYSFS_READ_ONLY, adapter_online_show, NULL };

static void adapter_update(acpi_adapter_t *adapter) {
    uint64_t online;
    if (uacpi_eval_simple_integer(adapter->node, "_PSR", &online) != UACPI_STATUS_OK) return;
    __atomic_store_n(&adapter->online, online != 0, __ATOMIC_RELEASE);
    if (adapter->device.registered) device_uevent_send(&adapter->device, DEVICE_ACTION_CHANGE);
    serial_puts(online ? "[ACPI] AC adapter online\n" : "[ACPI] AC adapter offline\n");
    cpu_frequency_power_source_changed(!online);
}

/* Linux's battery driver re-reads every battery on an AC event: the charge state changes with it. */
static uacpi_status adapter_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value) {
    (void)node;
    if (value != NOTIFY_STATUS_CHANGED) return UACPI_STATUS_OK;
    adapter_update(context);
    for (int index = 0; index < battery_count; index++) battery_update(&batteries[index]);
    return UACPI_STATUS_OK;
}

static int adapter_probe(device_t *model_device) {
    if (adapter_count == ADAPTER_MAXIMUM) return -ENOSPC;
    uacpi_namespace_node *node = acpi_bus_node(model_device);
    acpi_adapter_t *adapter = &adapters[adapter_count];
    adapter->node = node;
    device_name(node, adapter->name);
    if (!power_supply_register(&adapter->device, node, adapter->name)) return -ENOMEM;
    adapter_count++;
    sysfs_attribute_add(adapter->device.sysfs_directory, &type_attribute, "Mains", &adapter->device.bindings);
    sysfs_attribute_add(adapter->device.sysfs_directory, &online_attribute, adapter, &adapter->device.bindings);
    uacpi_install_notify_handler(node, adapter_notify, adapter);
    model_device->driver_data = adapter;
    adapter_update(adapter);
    return 0;
}

static const char *const battery_identifiers[] = { "PNP0C0A", NULL };
static const char *const adapter_identifiers[] = { "ACPI0003", NULL };
static device_driver_t battery_driver = { .name = "battery", .bus = &acpi_bus_type, .identifiers = battery_identifiers, .probe = battery_probe };
static device_driver_t adapter_driver = { .name = "ac", .bus = &acpi_bus_type, .identifiers = adapter_identifiers, .probe = adapter_probe };

void acpi_power_supply_initialize(void) {
    driver_register(&adapter_driver);
    driver_register(&battery_driver);
}
