/* kernel/power/device_power.c — /sys/power/pm_test and state: the Linux PM test interface that runs the device suspend/resume cycle. */
#include "device/device.h"
#include "block/block.h"
#include "vfs/vfs.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

#define EINVAL 22
#define EBUSY 16
#define FREEZER_TIMEOUT_TICKS (5 * SYSTEM_TIMER_TICKS_PER_SECOND)

/* Linux pm_test levels (kernel/power/main.c) in their order; "freezer" and "devices" are implemented here. */
typedef enum { PM_TEST_NONE, PM_TEST_CORE, PM_TEST_PROCESSORS, PM_TEST_PLATFORM, PM_TEST_DEVICES, PM_TEST_FREEZER, PM_TEST_COUNT } pm_test_level_t;

static const char *const pm_test_names[PM_TEST_COUNT] = { "none", "core", "processors", "platform", "devices", "freezer" };
static pm_test_level_t pm_test_level;
static int test_running;
static int power_object;   /* the attributes' object: /sys/power is never removed */

/* A written value without its trailing newline equals name. */
static int written_value_is(const char *buffer, uint64_t length, const char *name) {
    if (length && buffer[length - 1] == '\n') length--;
    uint64_t index = 0;
    for (; index < length && name[index]; index++)
        if (buffer[index] != name[index]) return 0;
    return index == length && !name[index];
}

static int pm_test_show(void *object, text_t *text) {
    (void)object;
    for (int level = 0; level < PM_TEST_COUNT; level++) {
        if (level) text_append(text, " ");
        if (level == (int)pm_test_level) text_append(text, "[");
        text_append(text, pm_test_names[level]);
        if (level == (int)pm_test_level) text_append(text, "]");
    }
    text_append(text, "\n");
    return 0;
}

static int pm_test_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    if (test_running) return -EBUSY;
    for (int level = 0; level < PM_TEST_COUNT; level++)
        if (written_value_is(buffer, length, pm_test_names[level])) { pm_test_level = (pm_test_level_t)level; return 0; }
    return -EINVAL;
}

/* Diagnostic levels only. No platform sleep is advertised outside pm_test. */
static int test_supported(void) {
    return pm_test_level == PM_TEST_DEVICES || pm_test_level == PM_TEST_FREEZER;
}

static int state_show(void *object, text_t *text) {
    (void)object;
    text_append(text, test_supported() ? "mem\n" : "\n");
    return 0;
}

static int device_test(void) {
    vfs_sync_all();
    block_io_suspend();
    int result = device_power_debug_cycle();
    block_io_resume();
    return result;
}

/* Freeze at the return-to-user barrier before touching storage or devices. Thaw even on resume failure. */
static int run_power_test(void) {
    int result = cgroup_power_freeze(tick_count + FREEZER_TIMEOUT_TICKS);
    if (result) return result;
    if (pm_test_level == PM_TEST_DEVICES) result = device_test();
    cgroup_power_thaw();
    return result;
}

static int state_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    if (!written_value_is(buffer, length, "mem") || !test_supported()) return -EINVAL;
    if (test_running) return -EBUSY;
    test_running = 1;
    int result = run_power_test();
    test_running = 0;
    return result;
}

static const sysfs_attribute_t pm_test_attribute = { "pm_test", SYSFS_READ_WRITE, pm_test_show, pm_test_store };
static const sysfs_attribute_t state_attribute = { "state", SYSFS_READ_WRITE, state_show, state_store };

void device_power_initialize(void) {
    static sysfs_binding_t *bindings;
    vnode_t *directory = sysfs_directory("power");
    sysfs_attribute_add(directory, &pm_test_attribute, &power_object, &bindings);
    sysfs_attribute_add(directory, &state_attribute, &power_object, &bindings);
}
