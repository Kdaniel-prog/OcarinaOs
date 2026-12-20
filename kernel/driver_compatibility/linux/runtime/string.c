/* kernel/driver_compatibility/linux/runtime/string.c — memory and string functions Linux code (and GCC) call. */
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/overflow.h>
#include <linux/ctype.h>
#include <linux/minmax.h>

void *memcpy(void *destination, const void *source, size_t count)
{
    unsigned char *to = destination;
    const unsigned char *from = source;
    while (count--)
        *to++ = *from++;
    return destination;
}

void *memmove(void *destination, const void *source, size_t count)
{
    unsigned char *to = destination;
    const unsigned char *from = source;
    if (to < from)
        return memcpy(destination, source, count);
    while (count--)
        to[count] = from[count];
    return destination;
}

int memcmp(const void *first, const void *second, size_t count)
{
    const unsigned char *left = first, *right = second;
    for (; count; count--, left++, right++)
        if (*left != *right)
            return *left - *right;
    return 0;
}

void *memchr(const void *source, int value, size_t count)
{
    const unsigned char *byte = source;
    for (; count; count--, byte++)
        if (*byte == (unsigned char)value)
            return (void *)byte;
    return NULL;
}

/* The first byte that differs from value, or NULL when all count bytes equal it. */
void *memchr_inv(const void *source, int value, size_t count)
{
    const unsigned char *byte = source;
    for (; count; count--, byte++)
        if (*byte != (unsigned char)value)
            return (void *)byte;
    return NULL;
}

size_t strlen(const char *text)
{
    const char *end = text;
    while (*end)
        end++;
    return end - text;
}

size_t strnlen(const char *text, size_t limit)
{
    size_t length = 0;
    while (length < limit && text[length])
        length++;
    return length;
}

int strcmp(const char *first, const char *second)
{
    while (*first && *first == *second) {
        first++;
        second++;
    }
    return (unsigned char)*first - (unsigned char)*second;
}

int strncmp(const char *first, const char *second, size_t count)
{
    for (; count; count--, first++, second++) {
        if (*first != *second)
            return (unsigned char)*first - (unsigned char)*second;
        if (!*first)
            break;
    }
    return 0;
}

char *strcpy(char *destination, const char *source)
{
    char *to = destination;
    while ((*to++ = *source++))
        ;
    return destination;
}

char *strncpy(char *destination, const char *source, size_t count)
{
    size_t index = 0;
    for (; index < count && source[index]; index++)
        destination[index] = source[index];
    for (; index < count; index++)
        destination[index] = '\0';
    return destination;
}

char *strcat(char *destination, const char *source)
{
    strcpy(destination + strlen(destination), source);
    return destination;
}

char *strchr(const char *text, int character)
{
    for (; *text != (char)character; text++)
        if (!*text)
            return NULL;
    return (char *)text;
}

char *strrchr(const char *text, int character)
{
    const char *last = NULL;
    do {
        if (*text == (char)character)
            last = text;
    } while (*text++);
    return (char *)last;
}

char *strstr(const char *text, const char *pattern)
{
    size_t pattern_length = strlen(pattern);
    for (; *text; text++)
        if (!memcmp(text, pattern, pattern_length))
            return (char *)text;
    return pattern_length ? NULL : (char *)text;
}

ssize_t sized_strscpy(char *destination, const char *source, size_t count)
{
    size_t length;
    if (count == 0)
        return -E2BIG;
    length = strnlen(source, count);
    if (length == count) {
        memcpy(destination, source, count - 1);
        destination[count - 1] = '\0';
        return -E2BIG;
    }
    memcpy(destination, source, length + 1);
    return length;
}

bool sysfs_streq(const char *first, const char *second)
{
    while (*first && *first == *second) {
        first++;
        second++;
    }
    if (*first == *second)
        return true;
    if (!*first && *second == '\n' && !second[1])
        return true;
    return *first == '\n' && !first[1] && !*second;
}

void *kmemdup_noprof(const void *source, size_t length, gfp_t flags)
{
    void *copy = kmalloc(length, flags);
    if (copy)
        memcpy(copy, source, length);
    return copy;
}

void *kmemdup_array(const void *source, size_t count, size_t element_size, gfp_t flags)
{
    size_t length;
    return check_mul_overflow(count, element_size, &length) ? NULL : kmemdup(source, length, flags);
}

char *kstrndup(const char *text, size_t limit, gfp_t flags)
{
    if (!text)
        return NULL;
    size_t length = strnlen(text, limit);
    char *copy = kmalloc(length + 1, flags);
    if (copy) {
        memcpy(copy, text, length);
        copy[length] = '\0';
    }
    return copy;
}

char *kstrdup(const char *text, gfp_t flags)
{
    return text ? kstrndup(text, strlen(text), flags) : NULL;
}

const char *kstrdup_const(const char *text, gfp_t flags)
{
    return kstrdup(text, flags);
}

void kfree_const(const void *pointer)
{
    kfree(pointer);
}

void *memscan(void *area, int value, size_t size)
{
    unsigned char *byte = area;
    while (size && *byte != (unsigned char)value) {
        byte++;
        size--;
    }
    return byte;
}

void memcpy_and_pad(void *destination, size_t destination_length, const void *source, size_t count, int pad)
{
    size_t copied = min(count, destination_length);
    memcpy(destination, source, copied);
    memset((char *)destination + copied, pad, destination_length - copied);
}

char *strnchr(const char *text, size_t count, int character)
{
    for (; count-- && *text; text++)
        if (*text == (char)character)
            return (char *)text;
    return NULL;
}

/* lib/vsprintf.c: base 0 takes 16 after "0x", 8 after "0", else 10; parsing stops at the first non-digit. */
long simple_strtol(const char *text, char **end, unsigned int base)
{
    bool negative = *text == '-';
    text += negative;
    bool hexadecimal_prefix = text[0] == '0' && tolower(text[1]) == 'x' && isxdigit(text[2]);
    if (!base)
        base = hexadecimal_prefix ? 16 : text[0] == '0' ? 8 : 10;
    if (base == 16 && hexadecimal_prefix)
        text += 2;
    unsigned long value = 0;
    for (;; text++) {
        int digit = isdigit(*text) ? *text - '0' : isalpha(*text) ? tolower(*text) - 'a' + 10 : (int)base;
        if (digit >= (int)base)
            break;
        value = value * base + digit;
    }
    if (end)
        *end = (char *)text;
    return negative ? -(long)value : (long)value;
}
