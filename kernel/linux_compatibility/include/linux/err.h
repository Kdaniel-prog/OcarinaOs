/* linux/err.h — error codes encoded in pointers. */
#pragma once
#include <linux/compiler_types.h>
#include <linux/types.h>
#include <linux/errno.h>

#define MAX_ERRNO 4095
#define IS_ERR_VALUE(value) unlikely((unsigned long)(void *)(value) >= (unsigned long)-MAX_ERRNO)

static inline void *ERR_PTR(long error)
{
    return (void *)error;
}

static inline long PTR_ERR(const void *pointer)
{
    return (long)pointer;
}

static inline bool IS_ERR(const void *pointer)
{
    return IS_ERR_VALUE((unsigned long)pointer);
}

static inline bool IS_ERR_OR_NULL(const void *pointer)
{
    return !pointer || IS_ERR(pointer);
}

static inline void *ERR_CAST(const void *pointer)
{
    return (void *)pointer;
}

static inline int PTR_ERR_OR_ZERO(const void *pointer)
{
    return IS_ERR(pointer) ? (int)PTR_ERR(pointer) : 0;
}
