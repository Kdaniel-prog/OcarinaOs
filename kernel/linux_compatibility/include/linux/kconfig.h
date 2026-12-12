/* linux/kconfig.h — the Kconfig options OcarinaOs presents to Linux drivers (force-included, like Linux's own build). */
#pragma once

#define CONFIG_X86          1
#define CONFIG_X86_64       1
#define CONFIG_64BIT        1
#define CONFIG_SMP          1
#define CONFIG_PCI          1
#define CONFIG_HAS_DMA      1
#define CONFIG_HAS_IOMEM    1
#define CONFIG_VIRTIO_ANCHOR 1
#define CONFIG_NR_CPUS      64
#define CONFIG_HZ           100

#define __ARG_PLACEHOLDER_1 0,
#define __take_second_arg(__ignored, value, ...) value
#define __is_defined(option) ___is_defined(option)
#define ___is_defined(value) ____is_defined(__ARG_PLACEHOLDER_##value)
#define ____is_defined(argument_or_junk) __take_second_arg(argument_or_junk 1, 0)

#define IS_BUILTIN(option)   __is_defined(option)
#define IS_MODULE(option)    __is_defined(option##_MODULE)
#define IS_ENABLED(option)   (IS_BUILTIN(option) || IS_MODULE(option))
#define IS_REACHABLE(option) IS_ENABLED(option)
