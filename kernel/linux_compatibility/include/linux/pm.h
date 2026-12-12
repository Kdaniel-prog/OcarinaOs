/* linux/pm.h — power management callbacks; system sleep is not supported yet (CONFIG_PM_SLEEP is off). */
#pragma once
#include <linux/types.h>

struct device;

typedef struct pm_message {
    int event;
} pm_message_t;

struct dev_pm_ops {
    int (*prepare)(struct device *dev);
    void (*complete)(struct device *dev);
    int (*suspend)(struct device *dev);
    int (*resume)(struct device *dev);
    int (*freeze)(struct device *dev);
    int (*thaw)(struct device *dev);
    int (*poweroff)(struct device *dev);
    int (*restore)(struct device *dev);
    int (*suspend_late)(struct device *dev);
    int (*resume_early)(struct device *dev);
    int (*suspend_noirq)(struct device *dev);
    int (*resume_noirq)(struct device *dev);
    int (*runtime_suspend)(struct device *dev);
    int (*runtime_resume)(struct device *dev);
    int (*runtime_idle)(struct device *dev);
};

#define PTR_IF(condition, pointer) ((condition) ? (pointer) : NULL)
#define pm_ptr(pointer)            PTR_IF(IS_ENABLED(CONFIG_PM), (pointer))
#define pm_sleep_ptr(pointer)      PTR_IF(IS_ENABLED(CONFIG_PM_SLEEP), (pointer))
#define SET_SYSTEM_SLEEP_PM_OPS(suspend_function, resume_function)
#define SET_RUNTIME_PM_OPS(suspend_function, resume_function, idle_function)
#define DEFINE_SIMPLE_DEV_PM_OPS(name, suspend_function, resume_function) \
    static const struct dev_pm_ops name = { .suspend = PTR_IF(0, suspend_function), \
                                            .resume = PTR_IF(0, resume_function) }
#define SIMPLE_DEV_PM_OPS(name, suspend_function, resume_function) \
    DEFINE_SIMPLE_DEV_PM_OPS(name, suspend_function, resume_function)
