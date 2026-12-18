/* kernel/power/sleep/sleep_sysfs.c — /sys/power/state, mem_sleep and pm_test as Linux kernel/power/main.c has them (see docs/drivers/sleep.md). */
#include "system_sleep.h"
#include "device/device.h"
#include "vfs/vfs.h"
#include <stddef.h>

#define EINVAL 22
#define EBUSY 16

static const char *const pm_test_names[SYSTEM_SLEEP_TEST_COUNT] = { "none", "core", "processors", "platform", "devices", "freezer" };
static system_sleep_test_t pm_test_level;
static int                 memory_sleep_choice = -1;   /* 1: "mem" means S3, 0: s2idle, -1: Linux's default not taken yet */
static int                 sleep_running;
static int                 power_object;        /* the attributes' object: /sys/power is never removed */

/* Linux's default is deep when the firmware offers it; ACPI is up only after /sys/power. */
static int memory_sleep_deep(void) {
    if (memory_sleep_choice < 0) memory_sleep_choice = system_sleep_memory_available();
    return memory_sleep_choice;
}

/* A written value without its trailing newline equals name. */
static int written_value_is(const char *buffer, uint64_t length, const char *name) {
    if (length && buffer[length - 1] == '\n') length--;
    uint64_t index = 0;
    for (; index < length && name[index]; index++)
        if (buffer[index] != name[index]) return 0;
    return index == length && !name[index];
}

static void append_choice(text_t *text, const char *name, int selected) {
    text_append(text, selected ? "[" : "");
    text_append(text, name);
    text_append(text, selected ? "]" : "");
}

static int pm_test_show(void *object, text_t *text) {
    (void)object;
    for (int level = 0; level < SYSTEM_SLEEP_TEST_COUNT; level++) {
        if (level) text_append(text, " ");
        append_choice(text, pm_test_names[level], level == (int)pm_test_level);
    }
    text_append(text, "\n");
    return 0;
}

static int pm_test_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    if (sleep_running) return -EBUSY;
    for (int level = 0; level < SYSTEM_SLEEP_TEST_COUNT; level++)
        if (written_value_is(buffer, length, pm_test_names[level])) { pm_test_level = (system_sleep_test_t)level; return 0; }
    return -EINVAL;
}

/* s2idle always works, so Linux lists "mem" on every machine: mem_sleep says which state it means. */
static int state_show(void *object, text_t *text) {
    (void)object;
    text_append(text, "freeze mem\n");
    return 0;
}

static int state_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    system_sleep_state_t state = SYSTEM_SLEEP_NONE;
    if (written_value_is(buffer, length, "freeze")) state = SYSTEM_SLEEP_IDLE;
    if (written_value_is(buffer, length, "mem")) state = memory_sleep_deep() ? SYSTEM_SLEEP_MEMORY : SYSTEM_SLEEP_IDLE;
    if (state == SYSTEM_SLEEP_NONE) return -EINVAL;
    if (__atomic_exchange_n(&sleep_running, 1, __ATOMIC_ACQUIRE)) return -EBUSY;
    int result = system_sleep_enter(state, pm_test_level);
    __atomic_store_n(&sleep_running, 0, __ATOMIC_RELEASE);
    return result;
}

static int memory_sleep_show(void *object, text_t *text) {
    (void)object;
    int deep = memory_sleep_deep();
    append_choice(text, "s2idle", !deep);
    if (system_sleep_memory_available()) {
        text_append(text, " ");
        append_choice(text, "deep", deep);
    }
    text_append(text, "\n");
    return 0;
}

static int memory_sleep_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    if (written_value_is(buffer, length, "s2idle")) memory_sleep_choice = 0;
    else if (written_value_is(buffer, length, "deep") && system_sleep_memory_available()) memory_sleep_choice = 1;
    else return -EINVAL;
    return 0;
}

static const sysfs_attribute_t pm_test_attribute = { "pm_test", SYSFS_READ_WRITE, pm_test_show, pm_test_store };
static const sysfs_attribute_t state_attribute = { "state", SYSFS_READ_WRITE, state_show, state_store };
static const sysfs_attribute_t memory_sleep_attribute = { "mem_sleep", SYSFS_READ_WRITE, memory_sleep_show, memory_sleep_store };

void system_sleep_sysfs_initialize(void) {
    static sysfs_binding_t *bindings;
    vnode_t *directory = sysfs_directory("power");
    sysfs_attribute_add(directory, &pm_test_attribute, &power_object, &bindings);
    sysfs_attribute_add(directory, &state_attribute, &power_object, &bindings);
    sysfs_attribute_add(directory, &memory_sleep_attribute, &power_object, &bindings);
}
