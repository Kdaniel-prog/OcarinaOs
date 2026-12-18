/* kernel/driver_compatibility/linux/runtime/printk.c — Linux logging, warnings and panics in the OcarinaOs kernel log. */
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/string.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include "driver_compatibility/linux/kernel_bridge.h"

#define LOG_LINE_SIZE 512
#define LOG_PREFIX    "[linux] "

int oops_in_progress;   /* the kernel panics instead of oopsing, so Linux code never sees an oops in progress */
static bool line_open;  /* the last record did not end its line; printk callers never run at the same time */

/* KERN_SOH prefixes give the level (Linux's default is warning) or mark a continuation (KERN_CONT). */
int vprintk(const char *format, va_list arguments)
{
    char line[LOG_LINE_SIZE];
    int length = vscnprintf(line, sizeof(line), format, arguments);
    const char *text = line;
    unsigned int level = LOGLEVEL_WARNING;
    int continuation = 0;
    for (; text[0] == KERN_SOH[0] && text[1]; text += 2) {
        if (text[1] == 'c')
            continuation = 1;
        else if (text[1] >= '0' && text[1] <= '7')
            level = (unsigned int)(text[1] - '0');
    }
    if (!continuation)   // a new record ends an open line, as Linux's printk does
        linux_compatibility_log_write(level, line_open ? "\n" LOG_PREFIX : LOG_PREFIX);
    linux_compatibility_log_write(level, text);
    if (*text)
        line_open = text[strlen(text) - 1] != '\n';
    return length;
}

int _printk(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int length = vprintk(format, arguments);
    va_end(arguments);
    return length;
}

int _printk_deferred(const char *format, ...)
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
    linux_compatibility_panic(line);
}

void warn_slowpath_fmt(const char *file, const int line, unsigned taint, const char *format, ...)
{
    (void)taint;
    printk(KERN_WARNING "WARNING at %s:%d\n", file, line);
    if (!format)
        return;
    va_list arguments;
    va_start(arguments, format);
    vprintk(format, arguments);
    va_end(arguments);
}

/* There is no unwinder: the report names the task and the call site. */
void dump_stack(void)
{
    printk(KERN_EMERG "dump_stack called from %lx by %s\n", (unsigned long)__builtin_return_address(0), current->comm);
}

void linux_compatibility_bug(const char *file, int line)
{
    panic("BUG at %s:%d", file, line);
}

const char *dev_driver_string(const struct device *dev)
{
    const struct device_driver *driver = READ_ONCE(dev->driver);
    if (driver)
        return driver->name;
    return dev->bus ? dev->bus->name : dev->class ? dev->class->name : "";
}

void _dev_printk(const char *level, const struct device *dev, const char *format, ...)
{
    struct va_format message;
    va_list arguments;
    va_start(arguments, format);
    message.fmt = format;
    message.va = &arguments;
    const char *driver = dev ? dev_driver_string(dev) : NULL;
    if (dev)
        printk("%s%s%s%s: %pV", level, driver, *driver ? " " : "", dev_name(dev), &message);
    else
        printk("%s(NULL device): %pV", level, &message);
    va_end(arguments);
}

#define DEFINE_DEVICE_LOG_FUNCTION(function, level)                     \
void function(const struct device *dev, const char *format, ...)        \
{                                                                       \
    struct va_format message;                                           \
    va_list arguments;                                                  \
    va_start(arguments, format);                                        \
    message.fmt = format;                                               \
    message.va = &arguments;                                            \
    _dev_printk(level, dev, "%pV", &message);                           \
    va_end(arguments);                                                  \
}

DEFINE_DEVICE_LOG_FUNCTION(_dev_emerg, KERN_EMERG)
DEFINE_DEVICE_LOG_FUNCTION(_dev_alert, KERN_ALERT)
DEFINE_DEVICE_LOG_FUNCTION(_dev_crit, KERN_CRIT)
DEFINE_DEVICE_LOG_FUNCTION(_dev_err, KERN_ERR)
DEFINE_DEVICE_LOG_FUNCTION(_dev_warn, KERN_WARNING)
DEFINE_DEVICE_LOG_FUNCTION(_dev_notice, KERN_NOTICE)
DEFINE_DEVICE_LOG_FUNCTION(_dev_info, KERN_INFO)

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
