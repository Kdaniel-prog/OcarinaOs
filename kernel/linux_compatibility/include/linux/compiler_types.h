/* linux/compiler_types.h — GCC attributes and annotations used by Linux code (force-included). */
#pragma once

#define __iomem
#define __user
#define __kernel
#define __force
#define __rcu
#define __percpu
#define __bitwise
#define __private
#define __must_hold(lock)
#define __acquires(lock)
#define __releases(lock)
#define __cond_acquires(lock)
#define __acquire(lock) (void)0
#define __release(lock) (void)0

#define __always_inline     inline __attribute__((__always_inline__))
#define noinline            __attribute__((__noinline__))
#define __noreturn          __attribute__((__noreturn__))
#define __packed            __attribute__((__packed__))
#define __aligned(bytes)    __attribute__((__aligned__(bytes)))
#define __section(name)     __attribute__((__section__(name)))
#define __used              __attribute__((__used__))
#define __maybe_unused      __attribute__((__unused__))
#define __always_unused     __attribute__((__unused__))
#define __weak              __attribute__((__weak__))
#define __cold              __attribute__((__cold__))
#define __pure              __attribute__((__pure__))
#define __malloc            __attribute__((__malloc__))
#define __must_check        __attribute__((__warn_unused_result__))
#define __printf(format_index, first_argument) __attribute__((__format__(printf, format_index, first_argument)))
#define __scanf(format_index, first_argument)  __attribute__((__format__(scanf, format_index, first_argument)))
#define __alloc_size(...)
#define __realloc_size(...)
#define __counted_by(member)
#define __nonstring
#define __randomize_layout
#define __no_randomize_layout
#define __designated_init
#define __init
#define __exit
#define __initdata
#define __initconst
#define __exitdata
#define __ref
#define __read_mostly
#define __ro_after_init
#define __cacheline_aligned          __aligned(64)
#define __cacheline_aligned_in_smp   __aligned(64)
#define ____cacheline_aligned        __aligned(64)
#define ____cacheline_aligned_in_smp __aligned(64)
#define notrace
#define __visible
#define __no_kcsan
#define __no_sanitize_address
#define fallthrough         __attribute__((__fallthrough__))
#define asm_inline          asm

#define likely(condition)   __builtin_expect(!!(condition), 1)
#define unlikely(condition) __builtin_expect(!!(condition), 0)
#define barrier()           __asm__ __volatile__("" : : : "memory")
#define __same_type(a, b)   __builtin_types_compatible_p(typeof(a), typeof(b))
#define __must_be_array(a)  0
#define __is_constexpr(expression) __builtin_constant_p(expression)

#define ___PASTE(a, b) a##b
#define __PASTE(a, b)  ___PASTE(a, b)
#define __UNIQUE_ID(prefix) __PASTE(__PASTE(__UNIQUE_ID_, prefix), __COUNTER__)

#define __unqual_scalar_typeof(expression) typeof(expression)
#define data_race(expression) (expression)
#define READ_ONCE(variable)          (*(const volatile typeof(variable) *)&(variable))
#define WRITE_ONCE(variable, value)  do { *(volatile typeof(variable) *)&(variable) = (value); } while (0)
