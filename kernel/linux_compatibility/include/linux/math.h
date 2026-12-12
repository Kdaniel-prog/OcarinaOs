/* linux/math.h — rounding and division helpers. */
#pragma once

#define DIV_ROUND_UP(dividend, divisor)       (((dividend) + (divisor) - 1) / (divisor))
#define DIV_ROUND_UP_ULL(dividend, divisor)   DIV_ROUND_UP((unsigned long long)(dividend), divisor)
#define DIV_ROUND_CLOSEST(dividend, divisor)  (((dividend) + ((divisor) / 2)) / (divisor))
#define roundup(value, step)                  ((((value) + (step) - 1) / (step)) * (step))
#define rounddown(value, step)                ((value) - ((value) % (step)))
#define round_up(value, power_of_two)         ((((value) - 1) | ((typeof(value))((power_of_two) - 1))) + 1)
#define round_down(value, power_of_two)       ((value) & ~((typeof(value))((power_of_two) - 1)))
#define mult_frac(value, numerator, denominator) \
    (((value) / (denominator)) * (numerator) + (((value) % (denominator)) * (numerator)) / (denominator))
#define abs(value) ({ typeof(value) __absolute = (value); __absolute < 0 ? -__absolute : __absolute; })
