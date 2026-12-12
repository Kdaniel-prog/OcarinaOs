/* linux/build_bug.h — compile-time assertions. */
#pragma once

#define BUILD_BUG_ON_ZERO(condition)      ((int)(sizeof(struct { int: (-!!(condition)); })))
#define BUILD_BUG_ON_MSG(condition, text) _Static_assert(!(condition), text)
#define BUILD_BUG_ON(condition)           ((void)sizeof(char[1 - 2 * !!(condition)]))
#define BUILD_BUG()                       BUILD_BUG_ON(1)
#define static_assert(expression, ...)    _Static_assert(expression, "" __VA_ARGS__)
