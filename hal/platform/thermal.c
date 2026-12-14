/* hal/platform/thermal.c — ACPI thermal zones (ACPI 6.5 chapter 11): trip points, fans, passive cooling through cpufreq, Linux /sys/class/thermal. */
#include "thermal.h"
#include "acpi.h"
#include "acpi_interpreter.h"
#include "acpi_processor.h"
#include "cpu_frequency.h"
#include "serial.h"
#include "system_timer.h"
#include "sched/timer.h"
#include "vfs/sysfs.h"
#include "vfs/vfs.h"
#include "../../kernel/core/kernel_services.h"
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>

#define MAXIMUM_ZONES                  8
#define MAXIMUM_FANS                   8
#define ACTIVE_TRIP_COUNT              10      /* _AC0.._AC9 */
#define MAXIMUM_LIST_DEVICES           8
#define MAXIMUM_CPUS                   64
#define KELVIN_OFFSET_DECIKELVIN       2732    /* Linux acpi thermal: 0 C = 273.2 K in tenths */
#define MILLIDEGREES_PER_DECIKELVIN    100
#define NANOSECONDS_PER_DECISECOND     100000000ULL
#define DEFAULT_PASSIVE_DECISECONDS    100     /* _TSP missing: re-check passive cooling every 10 s */
#define NOTIFY_TRIP_POINTS_CHANGED     0x81
#define NOTIFY_DEVICE_LISTS_CHANGED    0x82
#define VIRTUAL_THERMAL_DIRECTORY      "/sys/devices/virtual/thermal/"
#define CLASS_THERMAL_DIRECTORY        "/sys/class/thermal"

typedef struct {
    uacpi_namespace_node *node;
    char                  name[5];
    int                   on;
} fan_t;

typedef struct {
    uacpi_namespace_node *node;
    uint32_t index;
    char     name[5];
    int64_t  temperature, previous_temperature;        // deci-kelvin from _TMP
    int64_t  critical, hot, passive;                   // deci-kelvin, 0 = no such trip
    int64_t  active[ACTIVE_TRIP_COUNT];
    uint32_t active_count;
    uint8_t  active_fans[ACTIVE_TRIP_COUNT][MAXIMUM_LIST_DEVICES];   // indexes into fans
    uint8_t  active_fan_counts[ACTIVE_TRIP_COUNT];
    uint64_t passive_cpu_mask;                         // _PSL
    int64_t  passive_constant_1, passive_constant_2;   // _TC1, _TC2
    uint64_t passive_period, polling_period;           // _TSP, _TZP in nanoseconds (0 = no polling)
    uint32_t passive_steps;
    uint64_t next_poll;                                // monotonic nanoseconds, 0 = none
} thermal_zone_t;

typedef enum { TRIP_CRITICAL, TRIP_HOT, TRIP_PASSIVE, TRIP_ACTIVE } trip_kind_t;

typedef struct {
    thermal_zone_t *zone;
    trip_kind_t     kind;
    uint32_t        active_index;
} trip_t;

static thermal_zone_t zones[MAXIMUM_ZONES];
static uint32_t zone_count;
static fan_t fans[MAXIMUM_FANS];
static uint32_t fan_count;
static trip_t trips[MAXIMUM_ZONES][TRIP_ACTIVE + ACTIVE_TRIP_COUNT];
static timer_event_t poll_timer;

static int64_t evaluate_integer(uacpi_namespace_node *node, const char *name) {
    uint64_t value;
    return uacpi_eval_simple_integer(node, name, &value) == UACPI_STATUS_OK ? (int64_t)value : 0;
}

static void node_name(uacpi_namespace_node *node, char name[5]) {
    uacpi_object_name object_name = uacpi_namespace_node_name(node);
    for (int index = 0; index < 4; index++) name[index] = object_name.text[index];
    name[4] = '\0';
}

/* Deci-kelvin as degrees Celsius with one decimal, like "45.0 C". */
static void put_temperature(int64_t decikelvin) {
    int64_t tenths = decikelvin - KELVIN_OFFSET_DECIKELVIN;
    if (tenths < 0) { serial_puts("-"); tenths = -tenths; }
    serial_put_decimal((uint64_t)tenths / 10);
    serial_puts(".");
    serial_put_decimal((uint64_t)tenths % 10);
    serial_puts(" C");
}

static void zone_log(const thermal_zone_t *zone, const char *message) {
    serial_puts("[THERMAL] thermal_zone");
    serial_put_decimal(zone->index);
    serial_puts(" (");
    serial_puts(zone->name);
    serial_puts("): ");
    serial_puts(message);
}

/* ── Device lists: _ALx fans, _PSL processors, _PR0 power resources ───── */

typedef void (*list_visitor_t)(thermal_zone_t *zone, uint32_t list, uacpi_namespace_node *device);

/* Package elements that name devices are namepaths, resolved relative to scope (uACPI keeps them unresolved). */
static uacpi_namespace_node *package_device(uacpi_object *element, uacpi_namespace_node *scope) {
    uacpi_namespace_node *device = NULL;
    if (!uacpi_object_is_aml_namepath(element) || uacpi_object_resolve_as_aml_namepath(element, scope, &device) != UACPI_STATUS_OK)
        return NULL;
    return device;
}

static void list_visit(thermal_zone_t *zone, const char *method, uint32_t list, list_visitor_t visit) {
    uacpi_object *package = NULL;
    uacpi_object_array devices;
    if (uacpi_eval_simple_package(zone->node, method, &package) != UACPI_STATUS_OK) return;
    if (uacpi_object_get_package(package, &devices) == UACPI_STATUS_OK)
        for (uacpi_size index = 0; index < devices.count && index < MAXIMUM_LIST_DEVICES; index++) {
            uacpi_namespace_node *device = package_device(devices.objects[index], zone->node);
            if (device) visit(zone, list, device);
        }
    uacpi_object_unref(package);
}

static uint32_t fan_index(uacpi_namespace_node *device) {
    for (uint32_t index = 0; index < fan_count; index++)
        if (fans[index].node == device) return index;
    if (fan_count == MAXIMUM_FANS) return MAXIMUM_FANS;
    fans[fan_count].node = device;
    node_name(device, fans[fan_count].name);
    return fan_count++;
}

static void active_fan_add(thermal_zone_t *zone, uint32_t trip, uacpi_namespace_node *device) {
    uint32_t fan = fan_index(device);
    if (fan < MAXIMUM_FANS && zone->active_fan_counts[trip] < MAXIMUM_LIST_DEVICES)
        zone->active_fans[trip][zone->active_fan_counts[trip]++] = (uint8_t)fan;
}

static void passive_cpu_add(thermal_zone_t *zone, uint32_t list, uacpi_namespace_node *device) {
    (void)list;
    int cpu = acpi_processor_cpu_index(device);
    if (cpu != ACPI_PROCESSOR_NONE) zone->passive_cpu_mask |= 1ULL << cpu;
}

static void active_trips_read(thermal_zone_t *zone) {
    char active_name[] = "_AC0", list_name[] = "_AL0";
    zone->active_count = 0;
    for (uint32_t trip = 0; trip < ACTIVE_TRIP_COUNT; trip++) {
        active_name[3] = list_name[3] = (char)('0' + trip);
        zone->active[trip] = evaluate_integer(zone->node, active_name);
        if (!zone->active[trip]) break;
        zone->active_fan_counts[trip] = 0;
        list_visit(zone, list_name, trip, active_fan_add);
        zone->active_count++;
    }
}

/* Trip points and device lists; read again on Notify 0x81 and 0x82. */
static void zone_read_trips(thermal_zone_t *zone) {
    zone->critical = evaluate_integer(zone->node, "_CRT");
    zone->hot = evaluate_integer(zone->node, "_HOT");
    zone->passive = evaluate_integer(zone->node, "_PSV");
    zone->passive_constant_1 = evaluate_integer(zone->node, "_TC1");
    zone->passive_constant_2 = evaluate_integer(zone->node, "_TC2");
    zone->passive_period = (uint64_t)evaluate_integer(zone->node, "_TSP") * NANOSECONDS_PER_DECISECOND;
    if (!zone->passive_period) zone->passive_period = DEFAULT_PASSIVE_DECISECONDS * NANOSECONDS_PER_DECISECOND;
    zone->polling_period = (uint64_t)evaluate_integer(zone->node, "_TZP") * NANOSECONDS_PER_DECISECOND;
    zone->passive_cpu_mask = 0;
    if (zone->passive) list_visit(zone, "_PSL", 0, passive_cpu_add);
    active_trips_read(zone);
}

/* ── Cooling ──────────────────────────────────────────────────────────── */

static void power_resources_set(uacpi_namespace_node *device, const char *method) {
    uacpi_object *package = NULL;
    uacpi_object_array resources;
    if (uacpi_eval_simple_package(device, "_PR0", &package) != UACPI_STATUS_OK) return;
    if (uacpi_object_get_package(package, &resources) == UACPI_STATUS_OK)
        for (uacpi_size index = 0; index < resources.count; index++) {
            uacpi_namespace_node *resource = package_device(resources.objects[index], device);
            if (resource) uacpi_execute_simple(resource, method);
        }
    uacpi_object_unref(package);
}

/* A fan (PNP0C0B) runs in D0 and stops in D3: power resources, then _PS0/_PS3 (ACPI 6.5 sections 7.3 and 11.3). */
static void fan_set(fan_t *fan, int on) {
    if (fan->on == on) return;
    fan->on = on;
    if (on) power_resources_set(fan->node, "_ON");
    uacpi_execute_simple(fan->node, on ? "_PS0" : "_PS3");
    if (!on) power_resources_set(fan->node, "_OFF");
    serial_puts("[THERMAL] fan ");
    serial_puts(fan->name);
    serial_puts(on ? " on\n" : " off\n");
}

/* A fan runs while any zone is at or above an active trip that lists it. */
static void fans_update(void) {
    uint8_t wanted[MAXIMUM_FANS] = { 0 };
    for (uint32_t zone_index = 0; zone_index < zone_count; zone_index++) {
        const thermal_zone_t *zone = &zones[zone_index];
        for (uint32_t trip = 0; trip < zone->active_count; trip++)
            for (uint32_t index = 0; zone->temperature >= zone->active[trip] && index < zone->active_fan_counts[trip]; index++)
                wanted[zone->active_fans[trip][index]] = 1;
    }
    for (uint32_t fan = 0; fan < fan_count; fan++) fan_set(&fans[fan], wanted[fan]);
}

/* ACPI 6.5 section 11.1.5: trend = _TC1 * (Tn - Tn-1) + _TC2 * (Tn - Tpsv); one cpufreq step per sampling period. */
static void zone_passive(thermal_zone_t *zone) {
    if (!zone->passive || !zone->passive_cpu_mask || (!zone->passive_steps && zone->temperature < zone->passive)) return;
    int64_t trend = zone->passive_constant_1 * (zone->temperature - zone->previous_temperature) +
                    zone->passive_constant_2 * (zone->temperature - zone->passive);
    int direction = zone->temperature < zone->passive ? -1 : trend > 0 ? 1 : 0;
    uint32_t steps = zone->passive_steps;
    for (uint32_t cpu = 0; direction && cpu < MAXIMUM_CPUS; cpu++)
        if (zone->passive_cpu_mask & (1ULL << cpu)) steps = cpu_frequency_thermal_adjust(cpu, direction);
    if (steps == zone->passive_steps) return;
    zone->passive_steps = steps;
    zone_log(zone, "passive cooling step ");
    serial_put_decimal(steps);
    serial_puts(" on CPU mask 0x");
    serial_put_hex(zone->passive_cpu_mask, 1);
    serial_puts("\n");
}

/* Linux orderly_poweroff: flush the filesystems, then S5. */
static void zone_critical(const thermal_zone_t *zone) {
    zone_log(zone, "critical temperature ");
    put_temperature(zone->temperature);
    serial_puts(" reached (trip ");
    put_temperature(zone->critical);
    serial_puts("), powering off\n");
    vfs_sync_all();
    acpi_power_off();
}

static void zone_schedule_poll(thermal_zone_t *zone, uint64_t now) {
    int passive_active = zone->passive_steps || (zone->passive && zone->passive_cpu_mask && zone->temperature >= zone->passive);
    uint64_t period = passive_active ? zone->passive_period : zone->polling_period;
    zone->next_poll = period ? now + period : 0;
}

static void zone_update(thermal_zone_t *zone) {
    zone->previous_temperature = zone->temperature;
    zone->temperature = evaluate_integer(zone->node, "_TMP");
    if (zone->critical && zone->temperature >= zone->critical) zone_critical(zone);
    if (zone->hot && zone->temperature >= zone->hot && zone->previous_temperature < zone->hot)
        zone_log(zone, "hot trip reached (no suspend yet, see GAP-3)\n");
    zone_passive(zone);
    fans_update();
    zone_schedule_poll(zone, system_timer_nanoseconds());
}

/* ── Polling only where _TZP or passive cooling asks for it ─────────────── */

static void poll_timer_arm(void) {
    uint64_t earliest = 0;
    for (uint32_t index = 0; index < zone_count; index++)
        if (zones[index].next_poll && (!earliest || zones[index].next_poll < earliest)) earliest = zones[index].next_poll;
    if (earliest) timer_event_arm(&poll_timer, earliest);
    else timer_event_cancel(&poll_timer);
}

static void poll_timer_expired(timer_event_t *timer) {
    (void)timer;
    kernel_services_request(KERNEL_SERVICE_THERMAL);
}

void thermal_poll(void) {
    uint64_t now = system_timer_nanoseconds();
    for (uint32_t index = 0; index < zone_count; index++)
        if (zones[index].next_poll && zones[index].next_poll <= now) zone_update(&zones[index]);
    poll_timer_arm();
}

/* Runs in the ACPI work context (the kernel services thread), like the poll. */
static uacpi_status zone_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value) {
    (void)node;
    thermal_zone_t *zone = context;
    if (value == NOTIFY_TRIP_POINTS_CHANGED || value == NOTIFY_DEVICE_LISTS_CHANGED) zone_read_trips(zone);
    zone_log(zone, "Notify 0x");
    serial_put_hex(value, 2);
    serial_puts("\n");
    zone_update(zone);
    poll_timer_arm();
    return UACPI_STATUS_OK;
}

/* ── /sys/class/thermal ───────────────────────────────────────────────── */

static int64_t millidegrees(int64_t decikelvin) { return (decikelvin - KELVIN_OFFSET_DECIKELVIN) * MILLIDEGREES_PER_DECIKELVIN; }

static uint64_t show_signed(char *buffer, uint64_t capacity, int64_t value) {
    if (value >= 0) return sysfs_show_decimal(buffer, capacity, (uint64_t)value);
    buffer[0] = '-';
    return 1 + sysfs_show_decimal(buffer + 1, capacity - 1, (uint64_t)-value);
}

/* temp re-reads _TMP like Linux, since most zones never notify. */
static uint64_t show_temperature(void *object, char *buffer, uint64_t capacity) {
    const thermal_zone_t *zone = object;
    uint64_t value;
    int64_t decikelvin = uacpi_eval_simple_integer(zone->node, "_TMP", &value) == UACPI_STATUS_OK ? (int64_t)value : zone->temperature;
    return show_signed(buffer, capacity, millidegrees(decikelvin));
}

static uint64_t show_zone_type(void *object, char *buffer, uint64_t capacity) { (void)object; return sysfs_show_text(buffer, capacity, "acpitz"); }
static uint64_t show_mode(void *object, char *buffer, uint64_t capacity) { (void)object; return sysfs_show_text(buffer, capacity, "enabled"); }
static uint64_t show_policy(void *object, char *buffer, uint64_t capacity) { (void)object; return sysfs_show_text(buffer, capacity, "step_wise"); }

static int64_t trip_temperature(const trip_t *trip) {
    const thermal_zone_t *zone = trip->zone;
    return trip->kind == TRIP_CRITICAL ? zone->critical : trip->kind == TRIP_HOT ? zone->hot :
           trip->kind == TRIP_PASSIVE ? zone->passive : zone->active[trip->active_index];
}

static uint64_t show_trip_type(void *object, char *buffer, uint64_t capacity) {
    static const char *const names[] = { "critical", "hot", "passive", "active" };
    return sysfs_show_text(buffer, capacity, names[((const trip_t *)object)->kind]);
}

static uint64_t show_trip_temperature(void *object, char *buffer, uint64_t capacity) {
    return show_signed(buffer, capacity, millidegrees(trip_temperature(object)));
}

static uint64_t show_fan_type(void *object, char *buffer, uint64_t capacity) { (void)object; return sysfs_show_text(buffer, capacity, "Fan"); }
static uint64_t show_fan_maximum(void *object, char *buffer, uint64_t capacity) { (void)object; return sysfs_show_decimal(buffer, capacity, 1); }
static uint64_t show_fan_state(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, (uint64_t)((const fan_t *)object)->on);
}

static const sysfs_attribute_operations_t temperature_operations = { show_temperature, NULL };
static const sysfs_attribute_operations_t zone_type_operations = { show_zone_type, NULL };
static const sysfs_attribute_operations_t mode_operations = { show_mode, NULL };
static const sysfs_attribute_operations_t policy_operations = { show_policy, NULL };
static const sysfs_attribute_operations_t trip_type_operations = { show_trip_type, NULL };
static const sysfs_attribute_operations_t trip_temperature_operations = { show_trip_temperature, NULL };
static const sysfs_attribute_operations_t fan_type_operations = { show_fan_type, NULL };
static const sysfs_attribute_operations_t fan_maximum_operations = { show_fan_maximum, NULL };
static const sysfs_attribute_operations_t fan_state_operations = { show_fan_state, NULL };

/* <device_prefix><index> under /sys/devices/virtual/thermal, linked as /sys/class/thermal/<kind><index> like Linux. */
static vnode_t *class_device_add(const char *device_prefix, const char *kind, uint32_t index) {
    char path[SYSFS_PATH_MAX], name[SYSFS_PATH_MAX];
    sysfs_numbered_path(path, device_prefix, index, "");
    sysfs_numbered_path(name, kind, index, "");
    vnode_t *directory = sysfs_directory(path);
    sysfs_link_add(sysfs_directory(CLASS_THERMAL_DIRECTORY), name, path);
    return directory;
}

static void trip_add(vnode_t *directory, trip_t *trip, uint32_t number) {
    char name[SYSFS_PATH_MAX];
    sysfs_numbered_path(name, "trip_point_", number, "_type");
    sysfs_attribute_add(directory, name, &trip_type_operations, trip);
    sysfs_numbered_path(name, "trip_point_", number, "_temp");
    sysfs_attribute_add(directory, name, &trip_temperature_operations, trip);
}

/* Trip order of Linux's ACPI thermal driver: critical, hot, passive, then active 0..n. */
static void zone_sysfs_add(thermal_zone_t *zone) {
    vnode_t *directory = class_device_add(VIRTUAL_THERMAL_DIRECTORY "thermal_zone", "thermal_zone", zone->index);
    sysfs_attribute_add(directory, "type", &zone_type_operations, zone);
    sysfs_attribute_add(directory, "temp", &temperature_operations, zone);
    sysfs_attribute_add(directory, "mode", &mode_operations, zone);
    sysfs_attribute_add(directory, "policy", &policy_operations, zone);
    sysfs_attribute_add(directory, "available_policies", &policy_operations, zone);
    const int64_t fixed_trips[TRIP_ACTIVE] = { zone->critical, zone->hot, zone->passive };
    trip_t *zone_trips = trips[zone->index];
    uint32_t count = 0;
    for (uint32_t kind = TRIP_CRITICAL; kind < TRIP_ACTIVE; kind++)
        if (fixed_trips[kind]) zone_trips[count++] = (trip_t){ zone, (trip_kind_t)kind, 0 };
    for (uint32_t active = 0; active < zone->active_count; active++) zone_trips[count++] = (trip_t){ zone, TRIP_ACTIVE, active };
    for (uint32_t number = 0; number < count; number++) trip_add(directory, &zone_trips[number], number);
}

static void fan_sysfs_add(uint32_t index) {
    vnode_t *directory = class_device_add(VIRTUAL_THERMAL_DIRECTORY "cooling_device", "cooling_device", index);
    sysfs_attribute_add(directory, "type", &fan_type_operations, &fans[index]);
    sysfs_attribute_add(directory, "max_state", &fan_maximum_operations, &fans[index]);
    sysfs_attribute_add(directory, "cur_state", &fan_state_operations, &fans[index]);
}

/* ── Initialization ───────────────────────────────────────────────────── */

static void zone_report(const thermal_zone_t *zone) {
    zone_log(zone, "");
    put_temperature(zone->temperature);
    if (zone->critical) { serial_puts(", critical "); put_temperature(zone->critical); }
    if (zone->passive) { serial_puts(", passive "); put_temperature(zone->passive); }
    serial_puts(", ");
    serial_put_decimal(zone->active_count);
    serial_puts(" active trips\n");
}

static uacpi_iteration_decision zone_found(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)user;
    (void)depth;
    if (zone_count == MAXIMUM_ZONES) return UACPI_ITERATION_DECISION_BREAK;
    thermal_zone_t *zone = &zones[zone_count];
    zone->node = node;
    zone->index = zone_count++;
    node_name(node, zone->name);
    zone_read_trips(zone);
    zone->temperature = evaluate_integer(node, "_TMP");
    zone_report(zone);
    zone_sysfs_add(zone);
    uacpi_install_notify_handler(node, zone_notify, zone);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void thermal_initialize(void) {
    if (!acpi_interpreter_ready()) return;
    timer_event_initialize(&poll_timer, poll_timer_expired);
    uacpi_namespace_for_each_child(uacpi_namespace_root(), zone_found, NULL, UACPI_OBJECT_THERMAL_ZONE_BIT, UACPI_MAX_DEPTH_ANY, NULL);
    if (!zone_count) { serial_puts("[THERMAL] no ACPI thermal zones\n"); return; }
    for (uint32_t fan = 0; fan < fan_count; fan++) fan_sysfs_add(fan);
    for (uint32_t index = 0; index < zone_count; index++) zone_update(&zones[index]);
    poll_timer_arm();
}
