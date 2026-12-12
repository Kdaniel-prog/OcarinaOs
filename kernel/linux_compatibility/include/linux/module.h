/* linux/module.h — module metadata; every Linux driver is linked into the kernel. */
#pragma once
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/export.h>
#include <linux/moduleparam.h>
#include <linux/stringify.h>

struct module {
    const char *name;
};

#define THIS_MODULE ((struct module *)0)
#ifndef KBUILD_MODNAME
#define KBUILD_MODNAME "linux"
#endif

#define module_init(function) device_initcall(function)
#define module_exit(function) __exitcall(function)
#define MODULE_LICENSE(license)
#define MODULE_AUTHOR(author)
#define MODULE_DESCRIPTION(description)
#define MODULE_VERSION(version)
#define MODULE_ALIAS(alias)
#define MODULE_SOFTDEP(dependencies)
#define MODULE_FIRMWARE(firmware)
#define MODULE_IMPORT_NS(namespace)
#define MODULE_DEVICE_TABLE(type, name)

static inline bool try_module_get(struct module *module)
{
    (void)module;
    return true;
}

static inline void module_put(struct module *module)
{
    (void)module;
}
