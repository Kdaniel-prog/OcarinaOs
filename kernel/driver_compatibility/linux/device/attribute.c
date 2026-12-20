/* kernel/driver_compatibility/linux/device/attribute.c — a Linux device's attribute groups as sysfs files; show and store run under the Linux lock (see docs/drivers/linux-driver-compatibility.md, "Device attributes in sysfs"). */
#include <linux/device.h>
#include <linux/sysfs.h>
#include <linux/slab.h>
#include <linux/gfp.h>
#include <linux/string.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"
#include "driver_compatibility/linux/system_call/call.h"

#define ATTRIBUTE_SOURCE_COUNT 3   /* the class's, the type's and the device's own groups */

/* Counts the visible attributes of the device's unnamed groups and fills attributes when given; named groups would be subdirectories. */
static unsigned int attributes_walk(struct device *dev, linux_compatibility_attribute_t *attributes)
{
    const struct attribute_group *const *sources[ATTRIBUTE_SOURCE_COUNT] = {
        dev->class ? dev->class->dev_groups : NULL, dev->type ? dev->type->groups : NULL, dev->groups,
    };
    unsigned int count = 0;
    for (int source = 0; source < ATTRIBUTE_SOURCE_COUNT; source++)
        for (const struct attribute_group *const *group = sources[source]; group && *group; group++) {
            if ((*group)->name || !(*group)->attrs)
                continue;
            for (int index = 0; (*group)->attrs[index]; index++) {
                struct attribute *attribute = (*group)->attrs[index];
                umode_t mode = (*group)->is_visible ? (*group)->is_visible(&dev->kobj, attribute, index) : attribute->mode;
                if (!mode)
                    continue;
                if (attributes)
                    attributes[count] = (linux_compatibility_attribute_t){
                        .name = attribute->name, .mode = mode & 0777,
                        .attribute = container_of(attribute, struct device_attribute, attr),
                    };
                count++;
            }
        }
    return count;
}

linux_compatibility_attribute_t *linux_compatibility_device_attributes_collect(struct device *dev, unsigned int *count)
{
    *count = attributes_walk(dev, NULL);
    linux_compatibility_attribute_t *attributes = *count ? kcalloc(*count, sizeof(*attributes), GFP_KERNEL) : NULL;
    if (!attributes) {
        *count = 0;
        return NULL;
    }
    attributes_walk(dev, attributes);
    return attributes;
}

/* sysfs_emit insists on a page-aligned buffer, so the callback writes into a page of its own. */
static long attribute_show(struct device *dev, struct device_attribute *attribute, char *buffer, unsigned long size)
{
    if (!attribute->show)
        return -EIO;
    char *page = (char *)get_zeroed_page(GFP_KERNEL);
    if (!page)
        return -ENOMEM;
    ssize_t length = attribute->show(dev, attribute, page);
    if (length > 0) {
        length = min_t(ssize_t, length, (ssize_t)size);
        memcpy(buffer, page, length);
    }
    free_page((unsigned long)page);
    return length;
}

/* Linux hands store a NUL-terminated copy shorter than a page. */
static long attribute_store(struct device *dev, struct device_attribute *attribute, const char *buffer, unsigned long length)
{
    if (!attribute->store)
        return -EIO;
    if (length >= PAGE_SIZE)
        return -EINVAL;
    char *page = (char *)get_zeroed_page(GFP_KERNEL);
    if (!page)
        return -ENOMEM;
    memcpy(page, buffer, length);
    ssize_t result = attribute->store(dev, attribute, page, length);
    free_page((unsigned long)page);
    return result;
}

long linux_compatibility_attribute_show(void *device, void *attribute, char *buffer, unsigned long size)
{
    return LINUX_COMPATIBILITY_CALL(attribute_show(device, attribute, buffer, size), -ENOMEM);
}

long linux_compatibility_attribute_store(void *device, void *attribute, const char *buffer, unsigned long length)
{
    return LINUX_COMPATIBILITY_CALL(attribute_store(device, attribute, buffer, length), -ENOMEM);
}

