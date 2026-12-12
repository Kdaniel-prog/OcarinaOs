/* linux/kobject.h — kobjects: names, reference counts and uevent environments. */
#pragma once
#include <linux/types.h>
#include <linux/kref.h>
#include <linux/compiler_types.h>

#define UEVENT_NUM_ENVP     64
#define UEVENT_BUFFER_SIZE  2048

struct kobject {
    const char     *name;
    struct kobject *parent;
    struct kref     kref;
};

struct kobj_uevent_env {
    char *envp[UEVENT_NUM_ENVP];
    int   envp_idx;
    char  buf[UEVENT_BUFFER_SIZE];
    int   buflen;
};

static inline const char *kobject_name(const struct kobject *kobject)
{
    return kobject->name;
}

__printf(2, 3) int add_uevent_var(struct kobj_uevent_env *environment, const char *format, ...);
