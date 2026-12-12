/* linux/init.h — initcalls, collected in the linux_compatibility_initcalls section and run by level. */
#pragma once
#include <linux/compiler_types.h>

typedef int (*initcall_t)(void);
typedef void (*exitcall_t)(void);

struct linux_compatibility_initcall {
    initcall_t  function;
    int         level;
    const char *name;
};

#define __define_initcall(function, initcall_level) \
    static const struct linux_compatibility_initcall __PASTE(__initcall_, function) \
    __used __section("linux_compatibility_initcalls") __aligned(8) = { function, initcall_level, #function }

#define pure_initcall(function)      __define_initcall(function, 0)
#define core_initcall(function)      __define_initcall(function, 1)
#define postcore_initcall(function)  __define_initcall(function, 2)
#define arch_initcall(function)      __define_initcall(function, 3)
#define subsys_initcall(function)    __define_initcall(function, 4)
#define fs_initcall(function)        __define_initcall(function, 5)
#define device_initcall(function)    __define_initcall(function, 6)
#define late_initcall(function)      __define_initcall(function, 7)
#define __exitcall(function) \
    static inline exitcall_t __PASTE(__exitcall_, function)(void) { return function; }
