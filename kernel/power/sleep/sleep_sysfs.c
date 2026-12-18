/* kernel/power/sleep/sleep_sysfs.c — /sys/power/state, mem_sleep and pm_test as Linux kernel/power/main.c has them (see docs/drivers/sleep.md). */
#include "system_sleep.h"
#include "device/device.h"
#include "vfs/vfs.h"
#include "lib/locks/sleep_lock.h"
#include <stddef.h>

#define EINVAL 22
#define EBUSY 16

static const char *const pm_test_names[SYSTEM_SLEEP_TEST_COUNT] = { "none", "core", "processors", "platform", "devices", "freezer" };
static system_sleep_test_t pm_test_level;
static int                 memory_sleep_choice = -1;   /* 1: "mem" means S3, 0: s2idle, -1: Linux's default not taken yet */
static int                 sleep_running;
static sleep_lock_t        settings_lock = SLEEP_LOCK_INITIALIZER;   /* pm_test_level, memory_sleep_choice and sleep_running */
static int                 power_object;        /* the attributes' object: /sys/power is never removed */

/* settings_lock held. Linux's default is deep when the firmware offers it; ACPI is up only after /sys/power. */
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
    system_sleep_test_t current = __atomic_load_n(&pm_test_level, __ATOMIC_ACQUIRE);
    for (int level = 0; level < SYSTEM_SLEEP_TEST_COUNT; level++) {
        if (level) text_append(text, " ");
        append_choice(text, pm_test_names[level], level == (int)current);
    }
    text_append(text, "\n");
    return 0;
}

static int pm_test_store(void *object, const char *buffer, uint64_t length) {
    (void)object;
    int result = -EINVAL;
    sleep_lock_acquire(&settings_lock);
    for (int level = 0; level < SYSTEM_SLEEP_TEST_COUNT && result == -EINVAL; level++)
        if (written_value_is(buffer, length, pm_test_names[level])) {
            result = sleep_running ? -EBUSY : 0;
            if (!result) __atomic_store_n(&pm_test_level, (system_sleep_test_t)level, __ATOMIC_RELEASE);
        }
    sleep_lock_release(&settings_lock);
    return result;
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
    sleep_lock_acquire(&settings_lock);
    if (written_value_is(buffer, length, "freeze")) state = SYSTEM_SLEEP_IDLE;
    if (written_value_is(buffer, length, "mem")) state = memory_sleep_deep() ? SYSTEM_SLEEP_MEMORY : SYSTEM_SLEEP_IDLE;
    int result = state == SYSTEM_SLEEP_NONE ? -EINVAL : sleep_running ? -EBUSY : 0;
    if (!result) sleep_running = 1;
    system_sleep_test_t test = pm_test_level;
    sleep_lock_release(&settings_lock);
    if (result) return result;
    result = system_sleep_enter(state, test);   // the whole transition runs without settings_lock
    sleep_lock_acquire(&settings_lock);
    sleep_running = 0;
    sleep_lock_release(&settings_lock);
    return result;
}

static int memory_sleep_show(void *object, text_t *text) {
    (void)object;
    sleep_lock_acquire(&settings_lock);
    int deep = memory_sleep_deep();
    sleep_lock_release(&settings_lock);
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
    int choice = written_value_is(buffer, length, "s2idle") ? 0 :
                 written_value_is(buffer, length, "deep") && system_sleep_memory_available() ? 1 : -1;
    if (choice < 0) return -EINVAL;
    sleep_lock_acquire(&settings_lock);
    memory_sleep_choice = choice;
    sleep_lock_release(&settings_lock);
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
