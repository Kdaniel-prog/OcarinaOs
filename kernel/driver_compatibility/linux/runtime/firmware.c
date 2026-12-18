/* kernel/driver_compatibility/linux/runtime/firmware.c — request_firmware reads /lib/firmware/<name> from the OcarinaOs VFS. */
#include <linux/firmware.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define FIRMWARE_DIRECTORY "/lib/firmware/"

struct firmware_request {
    struct work_struct work;
    const char        *name;
    struct device     *dev;
    void              *context;
    void             (*callback)(const struct firmware *firmware, void *context);
};

static int firmware_load(struct firmware *firmware, const char *name)
{
    char *path = kasprintf(GFP_KERNEL, FIRMWARE_DIRECTORY "%s", name);
    int error = -ENOENT;
    if (!path)
        return -ENOMEM;
    long size = linux_compatibility_firmware_size(path);
    linux_compatibility_current_refresh();   // the VFS may sleep and let another Linux thread run
    if (size >= 0) {
        void *data = vmalloc(size ? size : 1);
        error = -ENOMEM;
        bool read = data && linux_compatibility_firmware_read(path, data, size);
        linux_compatibility_current_refresh();
        if (read) {
            firmware->data = data;
            firmware->size = size;
            error = 0;
        } else if (data) {
            vfree(data);
            error = -EIO;
        }
    }
    kfree(path);
    return error;
}

static int firmware_request(const struct firmware **firmware_result, const char *name, struct device *dev, bool warn)
{
    struct firmware *firmware = kzalloc(sizeof(*firmware), GFP_KERNEL);
    *firmware_result = NULL;
    if (!firmware)
        return -ENOMEM;
    int error = firmware_load(firmware, name);
    if (error) {
        if (dev && warn)
            dev_warn(dev, "firmware %s%s: load failed with error %d\n", FIRMWARE_DIRECTORY, name, error);
        kfree(firmware);
        return error;
    }
    *firmware_result = firmware;
    return 0;
}

int request_firmware(const struct firmware **firmware_result, const char *name, struct device *dev)
{
    return firmware_request(firmware_result, name, dev, true);
}

int firmware_request_nowarn(const struct firmware **firmware_result, const char *name, struct device *dev)
{
    return firmware_request(firmware_result, name, dev, false);
}

void release_firmware(const struct firmware *firmware)
{
    if (!firmware)
        return;
    vfree(firmware->data);
    kfree(firmware);
}

static void firmware_request_run(struct work_struct *work)
{
    struct firmware_request *request = container_of(work, struct firmware_request, work);
    const struct firmware *firmware;
    if (request_firmware(&firmware, request->name, request->dev))
        firmware = NULL;
    request->callback(firmware, request->context);
    put_device(request->dev);
    kfree_const(request->name);
    kfree(request);
}

int request_firmware_nowait(struct module *module, bool uevent, const char *name, struct device *dev, gfp_t flags,
                            void *context, void (*callback)(const struct firmware *firmware, void *context))
{
    (void)module;
    (void)uevent;
    struct firmware_request *request = kzalloc(sizeof(*request), flags);
    if (!request)
        return -ENOMEM;
    request->name = kstrdup_const(name, flags);
    if (!request->name) {
        kfree(request);
        return -ENOMEM;
    }
    request->dev = get_device(dev);
    request->context = context;
    request->callback = callback;
    INIT_WORK(&request->work, firmware_request_run);
    schedule_work(&request->work);
    return 0;
}
