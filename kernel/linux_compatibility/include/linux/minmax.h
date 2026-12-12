/* linux/minmax.h — type-checked minimum, maximum and clamp. */
#pragma once

#define __minmax_pick(a, b, operator) ({ typeof(a) __first = (a); typeof(b) __second = (b); \
    __first operator __second ? __first : __second; })
#define min(a, b)                 __minmax_pick(a, b, <)
#define max(a, b)                 __minmax_pick(a, b, >)
#define min_t(type, a, b)         __minmax_pick((type)(a), (type)(b), <)
#define max_t(type, a, b)         __minmax_pick((type)(a), (type)(b), >)
#define umin(a, b)                min_t(unsigned long long, a, b)
#define umax(a, b)                max_t(unsigned long long, a, b)
#define min3(a, b, c)             min(min(a, b), c)
#define max3(a, b, c)             max(max(a, b), c)
#define clamp(value, low, high)   min(max(value, low), high)
#define clamp_t(type, value, low, high) min_t(type, max_t(type, value, low), high)
#define clamp_val(value, low, high) clamp_t(typeof(value), value, low, high)
#define swap(a, b) do { typeof(a) __swap_temporary = (a); (a) = (b); (b) = __swap_temporary; } while (0)
