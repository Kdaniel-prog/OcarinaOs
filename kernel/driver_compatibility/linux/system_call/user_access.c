/* kernel/driver_compatibility/linux/system_call/user_access.c — Linux user-memory access, capabilities and kernel-vector iov_iters for driver code reached from system calls (see docs/drivers/bluetooth.md, "User memory"). */
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/pid.h>
#include "driver_compatibility/linux/device_bridge.h"
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"
#include "user_access.h"

/* current->journal_info marks the one kernel buffer copy_*_user may touch during a bounced call (docs/drivers/bluetooth.md, "User memory"). */
void linux_compatibility_kernel_buffer_enter(struct linux_compatibility_kernel_buffer *buffer, void *start, size_t length)
{
    buffer->start = (unsigned long)start;
    buffer->end = buffer->start + length;
    buffer->previous = current->journal_info;
    current->journal_info = buffer;
}

void linux_compatibility_kernel_buffer_leave(struct linux_compatibility_kernel_buffer *buffer)
{
    current->journal_info = buffer->previous;
}

static bool kernel_buffer_holds(const void *address, unsigned long length)
{
    const struct linux_compatibility_kernel_buffer *buffer = current ? current->journal_info : NULL;
    unsigned long start = (unsigned long)address;
    return buffer && start >= buffer->start && length <= buffer->end - start;
}

typedef unsigned long (*user_copy_t)(void *destination, const void *source, unsigned long length);

/* A fault may wait for the address-space lock, whose holders may call into Linux code: the Linux lock is dropped meanwhile, as Linux may sleep in a fault. */
static bool fault_unlock(void)
{
    bool dropped = !preempt_count() && !pagefault_disabled() && linux_compatibility_lock_held();
    if (dropped)
        linux_compatibility_lock_release();
    return dropped;
}

static void fault_relock(bool dropped)
{
    if (!dropped)
        return;
    linux_compatibility_lock_acquire();
    linux_compatibility_current_refresh();
}

static unsigned long user_copy_unlocked(user_copy_t copy, void *destination, const void *source, unsigned long length)
{
    bool dropped = fault_unlock();
    unsigned long left = copy(destination, source, length);
    fault_relock(dropped);
    return left;
}

long strncpy_from_user(char *destination, const char __user *source, long count)
{
    if (count <= 0)
        return 0;
    bool dropped = fault_unlock();
    long length = linux_compatibility_user_read_string(destination, (const void __force *)source, count);
    fault_relock(dropped);
    return length;
}

unsigned long _copy_from_user(void *to, const void __user *from, unsigned long length)
{
    if (kernel_buffer_holds((const void __force *)from, length)) {
        memcpy(to, (const void __force *)from, length);
        return 0;
    }
    unsigned long left = user_copy_unlocked(linux_compatibility_user_read, to, (const void __force *)from, length);
    if (left)
        memset(to + (length - left), 0, left);   // Linux zeroes what it could not copy
    return left;
}

unsigned long _copy_to_user(void __user *to, const void *from, unsigned long length)
{
    if (kernel_buffer_holds((void __force *)to, length)) {
        memcpy((void __force *)to, from, length);
        return 0;
    }
    return user_copy_unlocked(linux_compatibility_user_write, (void __force *)to, from, length);
}

/* get_user/put_user call these with x86's register convention (arch/x86/lib/getuser.S, putuser.S). */
unsigned long linux_compatibility_get_user(const void __user *address, unsigned int size, unsigned long *value);
unsigned long linux_compatibility_get_user(const void __user *address, unsigned int size, unsigned long *value)
{
    *value = 0;
    return _copy_from_user(value, address, size) ? -EFAULT : 0;
}

int linux_compatibility_put_user(void __user *address, unsigned int size, unsigned long value);
int linux_compatibility_put_user(void __user *address, unsigned int size, unsigned long value)
{
    return _copy_to_user(address, &value, size) ? -EFAULT : 0;
}

/* Linux's get_user/put_user register convention: every other caller-saved register is preserved (docs/drivers/bluetooth.md, "User memory"). */
#define GET_USER_STUB(size) \
    ".globl __get_user_" #size "\n__get_user_" #size ":\n" \
    "push %rcx\npush %rsi\npush %rdi\npush %r8\npush %r9\npush %r10\npush %r11\nsub $16, %rsp\n" \
    "mov %rax, %rdi\nmov $" #size ", %esi\nmov %rsp, %rdx\ncall linux_compatibility_get_user\nmov (%rsp), %rdx\n" \
    "add $16, %rsp\npop %r11\npop %r10\npop %r9\npop %r8\npop %rdi\npop %rsi\npop %rcx\nret\n" \
    ".globl __get_user_nocheck_" #size "\n.set __get_user_nocheck_" #size ", __get_user_" #size "\n"
#define PUT_USER_STUB(size) \
    ".globl __put_user_" #size "\n__put_user_" #size ":\n" \
    "push %rax\npush %rdx\npush %rsi\npush %rdi\npush %r8\npush %r9\npush %r10\npush %r11\n" \
    "mov %rcx, %rdi\nmov $" #size ", %esi\nmov %rax, %rdx\nsub $8, %rsp\ncall linux_compatibility_put_user\nadd $8, %rsp\n" \
    "mov %eax, %ecx\npop %r11\npop %r10\npop %r9\npop %r8\npop %rdi\npop %rsi\npop %rdx\npop %rax\nret\n" \
    ".globl __put_user_nocheck_" #size "\n.set __put_user_nocheck_" #size ", __put_user_" #size "\n"

asm(".text\n" GET_USER_STUB(1) GET_USER_STUB(2) GET_USER_STUB(4) GET_USER_STUB(8)
    PUT_USER_STUB(1) PUT_USER_STUB(2) PUT_USER_STUB(4) PUT_USER_STUB(8));

void linux_compatibility_signal_refresh(void)
{
    if (linux_compatibility_signal_pending())
        set_thread_flag(TIF_SIGPENDING);
    else
        clear_thread_flag(TIF_SIGPENDING);
}

bool capable(int capability)
{
    return linux_compatibility_capable(capability);
}

bool ns_capable(struct user_namespace *namespace, int capability)
{
    (void)namespace;
    return capable(capability);
}

bool file_ns_capable(const struct file *file, struct user_namespace *namespace, int capability)
{
    (void)file;
    return ns_capable(namespace, capability);
}

/* The shim builds only kernel-vector iterators: system calls hand over kernel copies of the caller's buffers. */
void iov_iter_kvec(struct iov_iter *iterator, unsigned int direction, const struct kvec *vectors, unsigned long count,
                   size_t length)
{
    WARN_ON(direction & ~(READ | WRITE));
    *iterator = (struct iov_iter){
        .iter_type = ITER_KVEC, .data_source = direction, .kvec = vectors, .nr_segs = count, .iov_offset = 0, .count = length,
    };
}

void iov_iter_advance(struct iov_iter *iterator, size_t bytes)
{
    if (WARN_ON_ONCE(!iov_iter_is_kvec(iterator)))
        return;
    bytes = min(bytes, iterator->count);
    iterator->count -= bytes;
    bytes += iterator->iov_offset;
    while (iterator->nr_segs && bytes >= iterator->kvec->iov_len) {
        bytes -= iterator->kvec->iov_len;
        iterator->kvec++;
        iterator->nr_segs--;
    }
    iterator->iov_offset = bytes;
}

void iov_iter_revert(struct iov_iter *iterator, size_t bytes)
{
    if (!bytes || WARN_ON_ONCE(!iov_iter_is_kvec(iterator)))
        return;
    iterator->count += bytes;
    while (bytes > iterator->iov_offset) {
        bytes -= iterator->iov_offset;
        iterator->kvec--;
        iterator->nr_segs++;
        iterator->iov_offset = iterator->kvec->iov_len;
    }
    iterator->iov_offset -= bytes;
}

typedef void (*segment_copy_t)(void *segment, void *kernel, size_t length);

static void into_segment(void *segment, void *kernel, size_t length) { memcpy(segment, kernel, length); }
static void from_segment(void *segment, void *kernel, size_t length) { memcpy(kernel, segment, length); }

static size_t kvec_copy(struct iov_iter *iterator, void *kernel, size_t bytes, segment_copy_t copy)
{
    if (WARN_ON_ONCE(!iov_iter_is_kvec(iterator)))
        return 0;
    size_t done = 0;
    bytes = min(bytes, iterator->count);
    while (done < bytes) {
        const struct kvec *vector = iterator->kvec;
        size_t part = min(bytes - done, vector->iov_len - iterator->iov_offset);
        copy(vector->iov_base + iterator->iov_offset, kernel + done, part);
        done += part;
        iov_iter_advance(iterator, part);
    }
    return done;
}

size_t _copy_to_iter(const void *address, size_t bytes, struct iov_iter *iterator)
{
    return kvec_copy(iterator, (void *)address, bytes, into_segment);
}

size_t _copy_from_iter(void *address, size_t bytes, struct iov_iter *iterator)
{
    return kvec_copy(iterator, address, bytes, from_segment);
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

/* ── Process ids and credentials: shim tasks carry no cred (see shared_signal in scheduling.c) ──── */

pid_t pid_vnr(struct pid *pid)
{
    return pid ? pid->numbers[0].nr : 0;
}

void __put_cred(struct cred *credentials)
{
    WARN_ON_ONCE(credentials);
}
