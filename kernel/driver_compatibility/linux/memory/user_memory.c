/* kernel/driver_compatibility/linux/memory/user_memory.c — Linux user-memory access (copy_*_user, get_user, put_user) on kernel/mm/virtual/user_memory.h. */
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/err.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

/* A fault anywhere fails the whole copy, so nothing was copied: Linux zero-fills the destination of a short read. */
unsigned long _copy_from_user(void *destination, const void __user *source, unsigned long length)
{
    if (!linux_compatibility_copy_from_user(destination, (unsigned long)source, length))
        return 0;
    memset(destination, 0, length);
    return length;
}

unsigned long _copy_to_user(void __user *destination, const void *source, unsigned long length)
{
    if (linux_compatibility_kernel_buffer_contains((const void __force *)destination, length)) {
        memcpy((void __force *)destination, source, length);
        return 0;
    }
    return linux_compatibility_copy_to_user((unsigned long)destination, source, length) ? length : 0;
}

/* The C halves of __get_user_N and __put_user_N below: 0 or -EFAULT. */
int linux_compatibility_user_read(unsigned long user_source, unsigned long length, unsigned long *value);
int linux_compatibility_user_write(unsigned long user_destination, unsigned long length, unsigned long value);

int linux_compatibility_user_read(unsigned long user_source, unsigned long length, unsigned long *value)
{
    *value = 0;
    return linux_compatibility_copy_from_user(value, user_source, length) ? -EFAULT : 0;
}

int linux_compatibility_user_write(unsigned long user_destination, unsigned long length, unsigned long value)
{
    return linux_compatibility_copy_to_user(user_destination, &value, length) ? -EFAULT : 0;
}

/* arch/x86/lib/getuser.S and putuser.S conventions: get takes the pointer in %rax, returns the error in %eax and the value in %rdx; put takes the pointer in %rcx and the value in %rax, returns the error in %ecx; other registers survive. */
#define USER_ACCESS_SAVE "push %rdi; push %rsi; push %r8; push %r9; push %r10; push %r11;"
#define USER_ACCESS_RESTORE "pop %r11; pop %r10; pop %r9; pop %r8; pop %rsi; pop %rdi;"
#define GET_USER(name, size) \
    ".globl " name "\n" name ":\n" USER_ACCESS_SAVE "push %rcx; sub $16, %rsp;" \
    "mov %rax, %rdi; mov $" #size ", %esi; mov %rsp, %rdx; call linux_compatibility_user_read;" \
    "mov (%rsp), %rdx; add $16, %rsp; pop %rcx;" USER_ACCESS_RESTORE "ret\n"
#define PUT_USER(name, size) \
    ".globl " name "\n" name ":\n" USER_ACCESS_SAVE "push %rax; push %rdx; sub $8, %rsp;" \
    "mov %rcx, %rdi; mov $" #size ", %esi; mov %rax, %rdx; call linux_compatibility_user_write;" \
    "mov %eax, %ecx; add $8, %rsp; pop %rdx; pop %rax;" USER_ACCESS_RESTORE "ret\n"

asm(".text\n"
    GET_USER("__get_user_1", 1) GET_USER("__get_user_2", 2) GET_USER("__get_user_4", 4) GET_USER("__get_user_8", 8)
    GET_USER("__get_user_nocheck_1", 1) GET_USER("__get_user_nocheck_2", 2)
    GET_USER("__get_user_nocheck_4", 4) GET_USER("__get_user_nocheck_8", 8)
    PUT_USER("__put_user_1", 1) PUT_USER("__put_user_2", 2) PUT_USER("__put_user_4", 4) PUT_USER("__put_user_8", 8)
    PUT_USER("__put_user_nocheck_1", 1) PUT_USER("__put_user_nocheck_2", 2)
    PUT_USER("__put_user_nocheck_4", 4) PUT_USER("__put_user_nocheck_8", 8));

long strncpy_from_user(char *destination, const char __user *source, long count)
{
    return count <= 0 ? 0 : linux_compatibility_copy_string_from_user(destination, (unsigned long)source, count);
}

/* mm/util.c: kernel copies of user buffers and strings, as ERR_PTR on failure. */
void *memdup_user(const void __user *source, size_t length)
{
    void *copy = kmalloc(length, GFP_USER | __GFP_NOWARN);
    if (!copy)
        return ERR_PTR(-ENOMEM);
    if (copy_from_user(copy, source, length)) {
        kfree(copy);
        return ERR_PTR(-EFAULT);
    }
    return copy;
}

void *vmemdup_user(const void __user *source, size_t length)
{
    void *copy = kvmalloc(length, GFP_USER);
    if (!copy)
        return ERR_PTR(-ENOMEM);
    if (copy_from_user(copy, source, length)) {
        kvfree(copy);
        return ERR_PTR(-EFAULT);
    }
    return copy;
}

void *memdup_user_nul(const void __user *source, size_t length)
{
    char *copy = kmalloc(length + 1, GFP_USER);
    if (!copy)
        return ERR_PTR(-ENOMEM);
    if (copy_from_user(copy, source, length)) {
        kfree(copy);
        return ERR_PTR(-EFAULT);
    }
    copy[length] = '\0';
    return copy;
}

/* A string longer than limit - 1 bytes is -EINVAL, as strnlen_user finds no NUL in it. */
char *strndup_user(const char __user *source, long limit)
{
    char *copy = limit > 0 ? kmalloc(limit, GFP_USER) : NULL;
    if (!copy)
        return ERR_PTR(limit > 0 ? -ENOMEM : -EINVAL);
    long length = strncpy_from_user(copy, source, limit);
    if (length >= 0 && length < limit)
        return copy;
    kfree(copy);
    return ERR_PTR(length < 0 ? length : -EINVAL);
}
