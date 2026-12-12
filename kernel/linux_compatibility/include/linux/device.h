/* linux/device.h — the Linux device model: devices, drivers, buses and managed resources (devres). */
#pragma once
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/pm.h>
#include <linux/gfp.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/dev_printk.h>
#include <linux/cpumask.h>
#include <linux/idr.h>
#include <linux/rcupdate.h>
#include <linux/mutex.h>
#include <linux/completion.h>

#define NUMA_NO_NODE (-1)

struct device;
struct device_driver;
struct device_node;
struct fwnode_handle;
struct device_attribute;

struct bus_type {
    const char *name;
    const char *dev_name;
    const struct attribute_group **bus_groups;
    const struct attribute_group **dev_groups;
    const struct attribute_group **drv_groups;
    int  (*match)(struct device *dev, const struct device_driver *driver);
    int  (*uevent)(const struct device *dev, struct kobj_uevent_env *environment);
    int  (*probe)(struct device *dev);
    void (*sync_state)(struct device *dev);
    void (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    const struct dev_pm_ops *pm;
    bool need_parent_lock;
};

enum probe_type {
    PROBE_DEFAULT_STRATEGY,
    PROBE_PREFER_ASYNCHRONOUS,
    PROBE_FORCE_SYNCHRONOUS,
};

struct device_driver {
    const char *name;
    const struct bus_type *bus;
    struct module *owner;
    const char *mod_name;
    bool suppress_bind_attrs;
    enum probe_type probe_type;
    const struct of_device_id *of_match_table;
    const struct acpi_device_id *acpi_match_table;
    int  (*probe)(struct device *dev);
    void (*sync_state)(struct device *dev);
    int  (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    int  (*suspend)(struct device *dev, pm_message_t state);
    int  (*resume)(struct device *dev);
    const struct attribute_group **groups;
    const struct attribute_group **dev_groups;
    const struct dev_pm_ops *pm;
    struct list_head bus_list_entry;
};

struct device_type {
    const char *name;
    const struct attribute_group **groups;
    int  (*uevent)(const struct device *dev, struct kobj_uevent_env *environment);
    void (*release)(struct device *dev);
    const struct dev_pm_ops *pm;
};

struct device_dma_parameters {
    unsigned int max_segment_size;
    unsigned int min_align_mask;
    unsigned long segment_boundary_mask;
};

struct device {
    struct kobject kobj;
    struct device *parent;
    const char *init_name;
    const struct device_type *type;
    const struct bus_type *bus;
    struct device_driver *driver;
    void *platform_data;
    void *driver_data;
    u64 *dma_mask;
    u64 coherent_dma_mask;
    struct device_dma_parameters *dma_parms;
    struct device_node *of_node;
    struct fwnode_handle *fwnode;
    dev_t devt;
    u32 id;
    const struct attribute_group **groups;
    void (*release)(struct device *dev);
    spinlock_t devres_lock;
    struct list_head devres_head;
    struct list_head bus_list_entry;
    bool registered;
};

static inline const char *dev_name(const struct device *dev)
{
    return dev->init_name ? dev->init_name : kobject_name(&dev->kobj);
}

static inline void *dev_get_drvdata(const struct device *dev) { return dev->driver_data; }
static inline void dev_set_drvdata(struct device *dev, void *data) { dev->driver_data = data; }
static inline struct device_node *dev_of_node(struct device *dev) { return dev->of_node; }
static inline bool device_is_registered(struct device *dev) { return dev->registered; }
static inline int dev_to_node(struct device *dev) { (void)dev; return NUMA_NO_NODE; }
static inline void set_dev_node(struct device *dev, int node) { (void)dev; (void)node; }

__printf(2, 3) int dev_set_name(struct device *dev, const char *format, ...);
void device_initialize(struct device *dev);
int  device_add(struct device *dev);
int  device_register(struct device *dev);
void device_del(struct device *dev);
void device_unregister(struct device *dev);
struct device *get_device(struct device *dev);
void put_device(struct device *dev);

int  bus_register(const struct bus_type *bus);
void bus_unregister(const struct bus_type *bus);
int  bus_for_each_dev(const struct bus_type *bus, struct device *start, void *data,
                      int (*function)(struct device *dev, void *data));
int  driver_register(struct device_driver *driver);
void driver_unregister(struct device_driver *driver);

static inline int device_create_file(struct device *dev, const struct device_attribute *attribute)
{
    (void)dev;
    (void)attribute;
    return 0;
}

static inline void device_remove_file(struct device *dev, const struct device_attribute *attribute)
{
    (void)dev;
    (void)attribute;
}

struct device_attribute {
    struct attribute attr;
    ssize_t (*show)(struct device *dev, struct device_attribute *attribute, char *buffer);
    ssize_t (*store)(struct device *dev, struct device_attribute *attribute, const char *buffer, size_t count);
};

#define DEVICE_ATTR(name, mode, show, store) struct device_attribute dev_attr_##name = __ATTR(name, mode, show, store)
#define DEVICE_ATTR_RO(name) struct device_attribute dev_attr_##name = __ATTR_RO(name)
#define DEVICE_ATTR_RW(name) struct device_attribute dev_attr_##name = __ATTR_RW(name)
#define DEVICE_ATTR_WO(name) struct device_attribute dev_attr_##name = __ATTR_WO(name)

typedef void (*dr_release_t)(struct device *dev, void *resource);

void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags) __malloc;
void  devm_kfree(struct device *dev, const void *pointer);
char *devm_kstrdup(struct device *dev, const char *text, gfp_t flags) __malloc;
int   devm_add_action(struct device *dev, void (*action)(void *data), void *data);
void  devm_remove_action(struct device *dev, void (*action)(void *data), void *data);
void  devres_release_all(struct device *dev);

static inline void *devm_kzalloc(struct device *dev, size_t size, gfp_t flags)
{
    return devm_kmalloc(dev, size, flags | __GFP_ZERO);
}

static inline void *devm_kmalloc_array(struct device *dev, size_t count, size_t size, gfp_t flags)
{
    return devm_kmalloc(dev, size_mul(count, size), flags);
}

static inline void *devm_kcalloc(struct device *dev, size_t count, size_t size, gfp_t flags)
{
    return devm_kmalloc_array(dev, count, size, flags | __GFP_ZERO);
}

static inline int devm_add_action_or_reset(struct device *dev, void (*action)(void *data), void *data)
{
    int error = devm_add_action(dev, action, data);
    if (error)
        action(data);
    return error;
}

#define module_driver(driver_variable, register_function, unregister_function, ...) \
    static int __init driver_variable##_init(void) \
    { return register_function(&(driver_variable), ##__VA_ARGS__); } \
    module_init(driver_variable##_init); \
    static void __exit driver_variable##_exit(void) \
    { unregister_function(&(driver_variable), ##__VA_ARGS__); } \
    module_exit(driver_variable##_exit);
