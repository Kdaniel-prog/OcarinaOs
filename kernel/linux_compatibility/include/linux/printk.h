/* linux/printk.h — kernel log output, sent to the OcarinaOs serial console. */
#pragma once
#include <linux/compiler_types.h>
#include <linux/stdarg.h>

#define KERN_SOH      "\001"
#define KERN_EMERG    KERN_SOH "0"
#define KERN_ALERT    KERN_SOH "1"
#define KERN_CRIT     KERN_SOH "2"
#define KERN_ERR      KERN_SOH "3"
#define KERN_WARNING  KERN_SOH "4"
#define KERN_NOTICE   KERN_SOH "5"
#define KERN_INFO     KERN_SOH "6"
#define KERN_DEBUG    KERN_SOH "7"
#define KERN_DEFAULT  ""
#define KERN_CONT     KERN_SOH "c"

struct va_format {
    const char *fmt;
    va_list    *va;
};

#ifndef pr_fmt
#define pr_fmt(format) format
#endif

__printf(1, 2) int printk(const char *format, ...);
__printf(1, 0) int vprintk(const char *format, va_list arguments);

#define no_printk(format, ...) ({ if (0) printk(format, ##__VA_ARGS__); 0; })
#define pr_emerg(format, ...)  printk(KERN_EMERG pr_fmt(format), ##__VA_ARGS__)
#define pr_alert(format, ...)  printk(KERN_ALERT pr_fmt(format), ##__VA_ARGS__)
#define pr_crit(format, ...)   printk(KERN_CRIT pr_fmt(format), ##__VA_ARGS__)
#define pr_err(format, ...)    printk(KERN_ERR pr_fmt(format), ##__VA_ARGS__)
#define pr_warn(format, ...)   printk(KERN_WARNING pr_fmt(format), ##__VA_ARGS__)
#define pr_notice(format, ...) printk(KERN_NOTICE pr_fmt(format), ##__VA_ARGS__)
#define pr_info(format, ...)   printk(KERN_INFO pr_fmt(format), ##__VA_ARGS__)
#define pr_cont(format, ...)   printk(KERN_CONT format, ##__VA_ARGS__)
#ifdef DEBUG
#define pr_debug(format, ...)  printk(KERN_DEBUG pr_fmt(format), ##__VA_ARGS__)
#else
#define pr_debug(format, ...)  no_printk(KERN_DEBUG pr_fmt(format), ##__VA_ARGS__)
#endif
#define pr_devel(format, ...)  pr_debug(format, ##__VA_ARGS__)

#define printk_once(format, ...) ({ static bool __printed_once; \
    if (!__printed_once) { __printed_once = true; printk(format, ##__VA_ARGS__); } })
#define pr_err_once(format, ...)  printk_once(KERN_ERR pr_fmt(format), ##__VA_ARGS__)
#define pr_warn_once(format, ...) printk_once(KERN_WARNING pr_fmt(format), ##__VA_ARGS__)
#define pr_info_once(format, ...) printk_once(KERN_INFO pr_fmt(format), ##__VA_ARGS__)
#define printk_ratelimited(format, ...) printk(format, ##__VA_ARGS__)
#define pr_err_ratelimited(format, ...)  pr_err(format, ##__VA_ARGS__)
#define pr_warn_ratelimited(format, ...) pr_warn(format, ##__VA_ARGS__)
#define pr_info_ratelimited(format, ...) pr_info(format, ##__VA_ARGS__)
