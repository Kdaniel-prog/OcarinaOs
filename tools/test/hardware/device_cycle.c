/* Host fault injection for the same device power ordering used by /sys/power/pm_test. */
#include "power/device_cycle.h"
#include <assert.h>
#include <string.h>

static char events[32];
static unsigned event_count;
static char fail_at;
static int reported_success;

void serial_puts(const char *text) {
    if (!strcmp(text, "[PM] devices resumed\n")) reported_success = 1;
}

static int record(device_t *device, char parent_event) {
    char event = device->parent ? parent_event + 1 : parent_event;
    assert(event_count + 1 < sizeof(events));
    events[event_count++] = event;
    return event == fail_at ? -5 : 0;
}

static int suspend_driver(device_t *device) { return record(device, 'A'); }
static int suspend_bus(device_t *device) { return record(device, 'C'); }
static int resume_bus(device_t *device) { return record(device, 'E'); }
static int resume_driver(device_t *device) { return record(device, 'G'); }

static int platform_sleep(void) { return record(&(device_t){ 0 }, 'P'); }

static void check_cycle(char failure, const char *expected) {
    const device_power_operations_t bus_power = { .suspend = suspend_bus, .resume = resume_bus };
    const device_power_operations_t driver_power = { .suspend = suspend_driver, .resume = resume_driver };
    bus_type_t bus = { .power = &bus_power };
    device_driver_t driver = { .power = &driver_power };
    device_t parent = { .bus = &bus, .driver = &driver };
    device_t child = { .bus = &bus, .driver = &driver, .parent = &parent, .power_previous = &parent };
    parent.power_next = &child;
    event_count = 0;
    reported_success = 0;
    fail_at = failure;
    assert(device_power_cycle(&parent, &child, platform_sleep) == (failure ? -5 : 0));
    events[event_count] = 0;
    assert(!strcmp(events, expected));
    assert(!parent.suspended && !child.suspended);
    assert(reported_success == !failure);
}

int main(void) {
    check_cycle(0, "BDACPEGFH");
    check_cycle('B', "B");
    check_cycle('A', "BDAFH");
    check_cycle('C', "BDACGFH");
    check_cycle('P', "BDACPEGFH");
    check_cycle('F', "BDACPEGF");
    check_cycle('G', "BDACPEGFH");
    return 0;
}
