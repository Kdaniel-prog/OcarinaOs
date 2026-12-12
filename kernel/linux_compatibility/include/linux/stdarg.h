/* linux/stdarg.h — variadic argument access. */
#pragma once

typedef __builtin_va_list va_list;
#define va_start(list, last_parameter) __builtin_va_start(list, last_parameter)
#define va_end(list)                   __builtin_va_end(list)
#define va_arg(list, type)             __builtin_va_arg(list, type)
#define va_copy(destination, source)   __builtin_va_copy(destination, source)
