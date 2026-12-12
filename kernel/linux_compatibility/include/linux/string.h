/* linux/string.h — memory and string functions. */
#pragma once
#include <linux/types.h>
#include <linux/compiler_types.h>
#include <linux/gfp_types.h>

void  *memcpy(void *destination, const void *source, size_t count);
void  *memmove(void *destination, const void *source, size_t count);
void  *memset(void *destination, int value, size_t count);
int    memcmp(const void *first, const void *second, size_t count);
void  *memchr(const void *source, int value, size_t count);
size_t strlen(const char *text);
size_t strnlen(const char *text, size_t limit);
int    strcmp(const char *first, const char *second);
int    strncmp(const char *first, const char *second, size_t count);
char  *strcpy(char *destination, const char *source);
char  *strncpy(char *destination, const char *source, size_t count);
char  *strcat(char *destination, const char *source);
char  *strchr(const char *text, int character);
char  *strrchr(const char *text, int character);
char  *strstr(const char *text, const char *pattern);
ssize_t strscpy(char *destination, const char *source, size_t count);
bool   sysfs_streq(const char *first, const char *second);

char  *kstrdup(const char *text, gfp_t flags) __malloc;
char  *kstrndup(const char *text, size_t limit, gfp_t flags) __malloc;
const char *kstrdup_const(const char *text, gfp_t flags);
void  *kmemdup(const void *source, size_t length, gfp_t flags) __malloc;
void   kfree_const(const void *pointer);

#define memset_io(address, value, count)            memset((void *)(address), value, count)
#define memcpy_fromio(destination, source, count)   memcpy(destination, (const void *)(source), count)
#define memcpy_toio(destination, source, count)     memcpy((void *)(destination), source, count)
