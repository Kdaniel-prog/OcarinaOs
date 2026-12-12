/* kernel/linux_compatibility/device.c — Linux device model: buses, devices, driver binding and devres. */
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/list.h>
#include <linux/errno.h>
#include "internal.h"

struct bus_private {
    const struct bus_type *bus;
    struct list_head       devices;
    struct list_head       drivers;
    struct list_head       entry;
};

/* The driver core's private halves (drivers/base/base.h); upstream headers leave them opaque. */
struct device_private {
    struct list_head bus_entry;
    struct device   *device;
};

struct driver_private {
    struct list_head      bus_entry;
    struct device_driver *driver;
};

struct devres_node {
    struct list_head entry;
    void           (*action)(void *data);
    void            *action_data;
    unsigned long long data[];
};

static LIST_HEAD(registered_buses);

static void devres_release_all(struct device *dev);

static struct bus_private *bus_private_find(const struct bus_type *bus)
{
    struct bus_private *private;
    list_for_each_entry(private, &registered_buses, entry)
        if (private->bus == bus)
            return private;
    return NULL;
}

int bus_register(const struct bus_type *bus)
{
    struct bus_private *private = kzalloc(sizeof(*private), GFP_KERNEL);
    if (!private)
        return -ENOMEM;
    private->bus = bus;
    INIT_LIST_HEAD(&private->devices);
    INIT_LIST_HEAD(&private->drivers);
    list_add_tail(&private->entry, &registered_buses);
    return 0;
}

void bus_unregister(const struct bus_type *bus)
{
    struct bus_private *private = bus_private_find(bus);
    if (private) {
        list_del(&private->entry);
        kfree(private);
    }
}

int dev_set_name(struct device *dev, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    char *name = kvasprintf(GFP_KERNEL, format, arguments);
    va_end(arguments);
    if (!name)
        return -ENOMEM;
    kfree(dev->kobj.name);
    dev->kobj.name = name;
    return 0;
}

void device_initialize(struct device *dev)
{
    kref_init(&dev->kobj.kref);
    spin_lock_init(&dev->devres_lock);
    INIT_LIST_HEAD(&dev->devres_head);
}

bool linux_compatibility_driver_attach(struct device *dev, struct device_driver *driver)
{
    const struct bus_type *bus = dev->bus;
    if (dev->driver || (bus->match && bus->match(dev, driver) <= 0))
        return false;
    dev->driver = driver;
    int error = bus->probe ? bus->probe(dev) : driver->probe ? driver->probe(dev) : 0;
    if (error) {
        devres_release_all(dev);
        dev->driver = NULL;
        printk(KERN_WARNING "%s %s: probe with driver %s failed with error %d\n", bus->name, dev_name(dev),
               driver->name, error);
        return false;
    }
    printk(KERN_INFO "%s %s: bound to driver %s\n", bus->name, dev_name(dev), driver->name);
    return true;
}

static void driver_detach(struct device *dev)
{
    if (!dev->driver)
        return;
    if (dev->bus && dev->bus->remove)
        dev->bus->remove(dev);
    else if (dev->driver->remove)
        dev->driver->remove(dev);
    devres_release_all(dev);
    dev->driver = NULL;
}

int device_add(struct device *dev)
{
    if (!dev->p) {
        dev->p = kzalloc(sizeof(*dev->p), GFP_KERNEL);
        if (!dev->p)
            return -ENOMEM;
        dev->p->device = dev;
        INIT_LIST_HEAD(&dev->p->bus_entry);
    }
    if (dev->init_name) {
        int error = dev_set_name(dev, "%s", dev->init_name);
        if (error)
            return error;
        dev->init_name = NULL;
    }
    if (!dev->kobj.name && dev->bus && dev->bus->dev_name)
        dev_set_name(dev, "%s%u", dev->bus->dev_name, dev->id);
    if (!dev->kobj.name)
        return -EINVAL;
    get_device(dev->parent);
    struct bus_private *private = dev->bus ? bus_private_find(dev->bus) : NULL;
    if (private) {
        struct driver_private *driver;
        list_add_tail(&dev->p->bus_entry, &private->devices);
        list_for_each_entry(driver, &private->drivers, bus_entry)
            if (linux_compatibility_driver_attach(dev, driver->driver))
                break;
    }
    return 0;
}

int device_register(struct device *dev)
{
    device_initialize(dev);
    return device_add(dev);
}

void device_del(struct device *dev)
{
    driver_detach(dev);
    list_del_init(&dev->p->bus_entry);
    put_device(dev->parent);
}

static void device_release(struct kref *kref)
{
    struct device *dev = container_of(kref, struct device, kobj.kref);
    const char *name = dev->kobj.name;
    struct device_private *private = dev->p;
    if (dev->release)
        dev->release(dev);
    else if (dev->type && dev->type->release)
        dev->type->release(dev);
    else
        printk(KERN_WARNING "device %s has no release function\n", name);
    kfree(private);
    kfree(name);
}

struct device *get_device(struct device *dev)
{
    if (dev)
        kref_get(&dev->kobj.kref);
    return dev;
}

void put_device(struct device *dev)
{
    if (dev)
        kref_put(&dev->kobj.kref, device_release);
}

void device_unregister(struct device *dev)
{
    device_del(dev);
    put_device(dev);
}

int driver_register(struct device_driver *driver)
{
    struct bus_private *private = bus_private_find(driver->bus);
    struct device_private *device;
    if (!private)
        return -EINVAL;
    driver->p = kzalloc(sizeof(*driver->p), GFP_KERNEL);
    if (!driver->p)
        return -ENOMEM;
    driver->p->driver = driver;
    list_add_tail(&driver->p->bus_entry, &private->drivers);
    list_for_each_entry(device, &private->devices, bus_entry)
        linux_compatibility_driver_attach(device->device, driver);
    return 0;
}

void driver_unregister(struct device_driver *driver)
{
    struct bus_private *private = bus_private_find(driver->bus);
    struct device_private *device;
    if (!private || !driver->p)
        return;
    list_for_each_entry(device, &private->devices, bus_entry)
        if (device->device->driver == driver)
            driver_detach(device->device);
    list_del(&driver->p->bus_entry);
    kfree(driver->p);
    driver->p = NULL;
}

static struct devres_node *devres_node_create(struct device *dev, size_t size, gfp_t flags)
{
    struct devres_node *node = kmalloc(sizeof(*node) + size, flags);
    unsigned long irq_flags;
    if (!node)
        return NULL;
    node->action = NULL;
    node->action_data = NULL;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_add(&node->entry, &dev->devres_head);
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    return node;
}

static struct devres_node *devres_node_take(struct device *dev, const void *data, void (*action)(void *data))
{
    struct devres_node *node;
    unsigned long irq_flags;
    spin_lock_irqsave(&dev->devres_lock, irq_flags);
    list_for_each_entry(node, &dev->devres_head, entry) {
        if ((action && node->action == action && node->action_data == data) || (!action && node->data == data)) {
            list_del(&node->entry);
            spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
            return node;
        }
    }
    spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
    return NULL;
}

void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags)
{
    struct devres_node *node = devres_node_create(dev, size, flags);
    return node ? node->data : NULL;
}

void devm_kfree(struct device *dev, const void *pointer)
{
    kfree(devres_node_take(dev, pointer, NULL));
}

char *devm_kstrdup(struct device *dev, const char *text, gfp_t flags)
{
    size_t length = strlen(text) + 1;
    char *copy = devm_kmalloc(dev, length, flags);
    if (copy)
        memcpy(copy, text, length);
    return copy;
}

int __devm_add_action(struct device *dev, void (*action)(void *data), void *data, const char *name)
{
    (void)name;
    struct devres_node *node = devres_node_create(dev, 0, GFP_KERNEL);
    if (!node)
        return -ENOMEM;
    node->action = action;
    node->action_data = data;
    return 0;
}

int devm_remove_action_nowarn(struct device *dev, void (*action)(void *data), void *data)
{
    struct devres_node *node = devres_node_take(dev, data, action);
    kfree(node);
    return node ? 0 : -ENOENT;
}

static void devres_release_all(struct device *dev)
{
    unsigned long irq_flags;
    for (;;) {
        spin_lock_irqsave(&dev->devres_lock, irq_flags);
        struct devres_node *node = list_first_entry_or_null(&dev->devres_head, struct devres_node, entry);
        if (node)
            list_del(&node->entry);
        spin_unlock_irqrestore(&dev->devres_lock, irq_flags);
        if (!node)
            return;
        if (node->action)
            node->action(node->action_data);
        kfree(node);
    }
}
