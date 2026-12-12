/* linux/bug.h — BUG and WARN assertions. */
#pragma once
#include <linux/compiler_types.h>
#include <linux/build_bug.h>
#include <linux/printk.h>

__noreturn __printf(1, 2) void panic(const char *format, ...);
void linux_compatibility_warn(const char *file, int line);

#define BUG() panic("BUG at %s:%d", __FILE__, __LINE__)
#define BUG_ON(condition) do { if (unlikely(condition)) BUG(); } while (0)
#define WARN(condition, format, ...) ({ int __warn_condition = !!(condition); \
    if (unlikely(__warn_condition)) { printk(KERN_WARNING format, ##__VA_ARGS__); \
        linux_compatibility_warn(__FILE__, __LINE__); } \
    unlikely(__warn_condition); })
#define WARN_ON(condition) ({ int __warn_condition = !!(condition); \
    if (unlikely(__warn_condition)) linux_compatibility_warn(__FILE__, __LINE__); \
    unlikely(__warn_condition); })
#define WARN_ONCE(condition, format, ...) ({ static bool __warned_once; int __warn_condition = !!(condition); \
    if (unlikely(__warn_condition) && !__warned_once) { __warned_once = true; WARN(1, format, ##__VA_ARGS__); } \
    unlikely(__warn_condition); })
#define WARN_ON_ONCE(condition) ({ static bool __warned_once; int __warn_condition = !!(condition); \
    if (unlikely(__warn_condition) && !__warned_once) { __warned_once = true; \
        linux_compatibility_warn(__FILE__, __LINE__); } \
    unlikely(__warn_condition); })
