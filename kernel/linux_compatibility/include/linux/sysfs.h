/* linux/sysfs.h — attribute declarations; OcarinaOs has no /sys yet, so attributes are accepted and not exposed. */
#pragma once
#include <linux/types.h>
#include <linux/compiler_types.h>

struct kobject;

struct attribute {
    const char *name;
    umode_t     mode;
};

struct bin_attribute;

struct attribute_group {
    const char            *name;
    umode_t              (*is_visible)(struct kobject *kobject, struct attribute *attribute, int index);
    struct attribute     **attrs;
    struct bin_attribute **bin_attrs;
};

#define __ATTR(attribute_name, attribute_mode, show_function, store_function) { \
    .attr = { .name = __stringify(attribute_name), .mode = (attribute_mode) }, \
    .show = show_function, .store = store_function }
#define __ATTR_RO(attribute_name)       __ATTR(attribute_name, 0444, attribute_name##_show, NULL)
#define __ATTR_RW(attribute_name)       __ATTR(attribute_name, 0644, attribute_name##_show, attribute_name##_store)
#define __ATTR_WO(attribute_name)       __ATTR(attribute_name, 0200, NULL, attribute_name##_store)
#define __ATTR_RO_MODE(attribute_name, attribute_mode) \
    __ATTR(attribute_name, attribute_mode, attribute_name##_show, NULL)

#define __ATTRIBUTE_GROUPS(group_name) \
    static const struct attribute_group *group_name##_groups[] = { &group_name##_group, NULL }
#define ATTRIBUTE_GROUPS(group_name) \
    static const struct attribute_group group_name##_group = { .attrs = group_name##_attrs }; \
    __ATTRIBUTE_GROUPS(group_name)

__printf(2, 3) int sysfs_emit(char *buffer, const char *format, ...);
__printf(3, 4) int sysfs_emit_at(char *buffer, int at, const char *format, ...);
