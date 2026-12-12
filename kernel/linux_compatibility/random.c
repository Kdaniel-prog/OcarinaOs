/* kernel/linux_compatibility/random.c — get_random_*: xorshift seeded from the time-stamp counter, not cryptographic (no hardware RNG driver feeds it yet). */
#include <linux/random.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <asm/tsc.h>

static u64 random_state;

static u64 random_next(void)
{
    if (!random_state)
        random_state = rdtsc() | 1;
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

void get_random_bytes(void *buffer, size_t length)
{
    u8 *bytes = buffer;
    while (length) {
        u64 value = random_next();
        size_t chunk = min(length, sizeof(value));
        memcpy(bytes, &value, chunk);
        bytes += chunk;
        length -= chunk;
    }
}

u32 get_random_u32(void)
{
    return (u32)random_next();
}

u16 get_random_u16(void)
{
    return (u16)random_next();
}

u8 get_random_u8(void)
{
    return (u8)random_next();
}

u32 __get_random_u32_below(u32 ceiling)
{
    return (u32)(mul_u32_u32(get_random_u32(), ceiling) >> 32);
}
