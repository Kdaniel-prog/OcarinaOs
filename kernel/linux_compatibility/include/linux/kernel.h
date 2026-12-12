/* linux/kernel.h — the grab-bag of core helpers most Linux code expects. */
#pragma once
#include <linux/compiler_types.h>
#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/stdarg.h>
#include <linux/const.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/stringify.h>
#include <linux/container_of.h>
#include <linux/minmax.h>
#include <linux/math.h>
#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/err.h>
#include <linux/bug.h>
#include <linux/printk.h>
#include <linux/sprintf.h>
#include <linux/cache.h>
#include <asm/byteorder.h>
#include <asm/processor.h>

#define ARRAY_SIZE(array)            (sizeof(array) / sizeof((array)[0]))
#define ALIGN(value, alignment)      (((value) + ((typeof(value))(alignment) - 1)) & ~((typeof(value))(alignment) - 1))
#define ALIGN_DOWN(value, alignment) ((value) & ~((typeof(value))(alignment) - 1))
#define PTR_ALIGN(pointer, alignment) ((typeof(pointer))ALIGN((unsigned long)(pointer), alignment))
#define IS_ALIGNED(value, alignment) (((value) & ((typeof(value))(alignment) - 1)) == 0)
#define upper_32_bits(value)         ((u32)(((value) >> 16) >> 16))
#define lower_32_bits(value)         ((u32)((value) & 0xffffffff))
#define upper_16_bits(value)         ((u16)((value) >> 16))
#define lower_16_bits(value)         ((u16)((value) & 0xffff))
#define u64_to_user_ptr(value)       ((void __user *)(uintptr_t)(value))
#define REPEAT_BYTE(byte)            ((~0UL / 0xff) * (byte))
#define typecheck(type, value)       ({ type __typecheck_dummy; typeof(value) __typecheck_other; \
    (void)(&__typecheck_dummy == &__typecheck_other); 1; })
#define might_sleep()                do { } while (0)
#define might_sleep_if(condition)    do { } while (0)
