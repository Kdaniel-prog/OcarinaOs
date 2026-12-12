/* linux/dev_printk.h — log lines prefixed with the driver and device name. */
#pragma once
#include <linux/printk.h>
#include <linux/compiler_types.h>

struct device;

#ifndef dev_fmt
#define dev_fmt(format) format
#endif

__printf(3, 4) void _dev_printk(const char *level, const struct device *dev, const char *format, ...);
__printf(3, 4) int dev_err_probe(const struct device *dev, int error, const char *format, ...);

#define dev_printk(level, dev, format, ...) _dev_printk(level, dev, format, ##__VA_ARGS__)
#define dev_emerg(dev, format, ...)  _dev_printk(KERN_EMERG, dev, dev_fmt(format), ##__VA_ARGS__)
#define dev_alert(dev, format, ...)  _dev_printk(KERN_ALERT, dev, dev_fmt(format), ##__VA_ARGS__)
#define dev_crit(dev, format, ...)   _dev_printk(KERN_CRIT, dev, dev_fmt(format), ##__VA_ARGS__)
#define dev_err(dev, format, ...)    _dev_printk(KERN_ERR, dev, dev_fmt(format), ##__VA_ARGS__)
#define dev_warn(dev, format, ...)   _dev_printk(KERN_WARNING, dev, dev_fmt(format), ##__VA_ARGS__)
#define dev_notice(dev, format, ...) _dev_printk(KERN_NOTICE, dev, dev_fmt(format), ##__VA_ARGS__)
#define dev_info(dev, format, ...)   _dev_printk(KERN_INFO, dev, dev_fmt(format), ##__VA_ARGS__)
#ifdef DEBUG
#define dev_dbg(dev, format, ...)    _dev_printk(KERN_DEBUG, dev, dev_fmt(format), ##__VA_ARGS__)
#else
#define dev_dbg(dev, format, ...)    ({ if (0) _dev_printk(KERN_DEBUG, dev, dev_fmt(format), ##__VA_ARGS__); })
#endif
#define dev_vdbg(dev, format, ...)   dev_dbg(dev, format, ##__VA_ARGS__)

#define dev_level_once(dev_level, dev, format, ...) ({ static bool __printed_once; \
    if (!__printed_once) { __printed_once = true; dev_level(dev, format, ##__VA_ARGS__); } })
#define dev_err_once(dev, format, ...)  dev_level_once(dev_err, dev, format, ##__VA_ARGS__)
#define dev_warn_once(dev, format, ...) dev_level_once(dev_warn, dev, format, ##__VA_ARGS__)
#define dev_info_once(dev, format, ...) dev_level_once(dev_info, dev, format, ##__VA_ARGS__)
#define dev_err_ratelimited(dev, format, ...)  dev_err(dev, format, ##__VA_ARGS__)
#define dev_warn_ratelimited(dev, format, ...) dev_warn(dev, format, ##__VA_ARGS__)
#define dev_info_ratelimited(dev, format, ...) dev_info(dev, format, ##__VA_ARGS__)
#define dev_dbg_ratelimited(dev, format, ...)  dev_dbg(dev, format, ##__VA_ARGS__)
