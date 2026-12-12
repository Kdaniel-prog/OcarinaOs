/* kernel/linux_compatibility/printk.c — Linux logging, warnings and panics on the OcarinaOs serial console. */
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/string.h>
#include <linux/mm.h>
#include "kernel_bridge.h"
#include "internal.h"

#define LOG_LINE_SIZE 512
#define LOG_PREFIX    "[linux] "

static const char *skip_level(const char *text)
{
    while (text[0] == KERN_SOH[0] && text[1])
        text += 2;
    return text;
}

int vprintk(const char *format, va_list arguments)
{
    char line[LOG_LINE_SIZE];
    int length = vscnprintf(line, sizeof(line), format, arguments);
    if (!(line[0] == KERN_SOH[0] && line[1] == 'c'))
        linux_compatibility_serial_write(LOG_PREFIX);
    linux_compatibility_serial_write(skip_level(line));
    return length;
}

int printk(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vprintk(format, arguments);
    va_end(arguments);
    return length;
}

void panic(const char *format, ...)
{
    char line[LOG_LINE_SIZE];
    va_list arguments;
    va_start(arguments, format);
    vscnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    linux_compatibility_serial_write(LOG_PREFIX "PANIC: ");
    linux_compatibility_serial_write(line);
    linux_compatibility_serial_write("\n");
    for (;;)
        __asm__ __volatile__("cli; hlt");
}

void linux_compatibility_warn(const char *file, int line)
{
    printk(KERN_WARNING "WARNING at %s:%d\n", file, line);
}

const char *linux_compatibility_device_driver_name(const struct device *dev)
{
    if (dev->driver)
        return dev->driver->name;
    return dev->bus ? dev->bus->name : "";
}

void _dev_printk(const char *level, const struct device *dev, const char *format, ...)
{
    struct va_format message;
    va_list arguments;
    va_start(arguments, format);
    message.fmt = format;
    message.va = &arguments;
    if (dev)
        printk("%s%s %s: %pV", level, linux_compatibility_device_driver_name(dev), dev_name(dev), &message);
    else
        printk("%s(NULL device): %pV", level, &message);
    va_end(arguments);
}

int dev_err_probe(const struct device *dev, int error, const char *format, ...)
{
    struct va_format message;
    va_list arguments;
    va_start(arguments, format);
    message.fmt = format;
    message.va = &arguments;
    if (error != -EPROBE_DEFER)
        _dev_printk(KERN_ERR, dev, "error %d: %pV", error, &message);
    va_end(arguments);
    return error;
}

int sysfs_emit(char *buffer, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vscnprintf(buffer, PAGE_SIZE, format, arguments);
    va_end(arguments);
    return length;
}

int sysfs_emit_at(char *buffer, int at, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vscnprintf(buffer + at, PAGE_SIZE - at, format, arguments);
    va_end(arguments);
    return length;
}

int add_uevent_var(struct kobj_uevent_env *environment, const char *format, ...)
{
    if (environment->envp_idx >= UEVENT_NUM_ENVP)
        return -ENOMEM;
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(&environment->buf[environment->buflen], sizeof(environment->buf) - environment->buflen,
                           format, arguments);
    va_end(arguments);
    if (length >= (int)sizeof(environment->buf) - environment->buflen)
        return -ENOMEM;
    environment->envp[environment->envp_idx++] = &environment->buf[environment->buflen];
    environment->buflen += length + 1;
    return 0;
}
