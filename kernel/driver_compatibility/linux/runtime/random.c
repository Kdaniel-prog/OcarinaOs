/* kernel/driver_compatibility/linux/runtime/random.c — get_random_*: the kernel ChaCha20 generator (kernel/lib/crypto/random.c) through the bridge. */
#include <linux/random.h>
#include <linux/math64.h>
#include "driver_compatibility/linux/kernel_bridge.h"

void get_random_bytes(void *buffer, size_t length)
{
    linux_compatibility_random_bytes(buffer, length);
}

u32 get_random_u32(void)
{
    u32 value;
    get_random_bytes(&value, sizeof(value));
    return value;
}

u16 get_random_u16(void)
{
    u16 value;
    get_random_bytes(&value, sizeof(value));
    return value;
}

u8 get_random_u8(void)
{
    u8 value;
    get_random_bytes(&value, sizeof(value));
    return value;
}

u32 __get_random_u32_below(u32 ceiling)
{
    return (u32)(mul_u32_u32(get_random_u32(), ceiling) >> 32);
}
