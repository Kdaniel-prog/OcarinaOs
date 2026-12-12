/* linux/firmware.h — firmware loading from /lib/firmware on the OcarinaOs VFS. */
#pragma once
#include <linux/types.h>
#include <linux/gfp_types.h>

struct device;
struct module;

struct firmware {
    size_t    size;
    const u8 *data;
    void     *priv;
};

int  request_firmware(const struct firmware **firmware, const char *name, struct device *dev);
int  request_firmware_nowait(struct module *module, bool uevent, const char *name, struct device *dev,
                             gfp_t flags, void *context, void (*callback)(const struct firmware *firmware,
                                                                          void *context));
void release_firmware(const struct firmware *firmware);

#define firmware_request_nowarn(firmware, name, dev) request_firmware(firmware, name, dev)
#define request_firmware_direct(firmware, name, dev) request_firmware(firmware, name, dev)
