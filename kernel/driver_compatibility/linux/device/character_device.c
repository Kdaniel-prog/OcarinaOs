/* kernel/driver_compatibility/linux/device/character_device.c — misc devices (/dev/vhci, /dev/uhid) as OcarinaOs device nodes; each open gets its own Linux struct file (see docs/drivers/bluetooth.md). */
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/bitmap.h>
#include <linux/string.h>
#include "driver_compatibility/linux/device_bridge.h"
#include "driver_compatibility/linux/system_call/call.h"
#include "driver_compatibility/linux/system_call/poll_forward.h"
#include "driver_compatibility/linux/system_call/user_access.h"

#define MISC_MAJOR_NUMBER     10
#define DYNAMIC_MINOR_FIRST   64   /* Linux hands out dynamic minors from here downwards, we upwards: none are fixed there */
#define DYNAMIC_MINOR_COUNT   64

struct character_file {
    struct file         file;
    struct poll_forward forward;
};

static DECLARE_BITMAP(dynamic_minors, DYNAMIC_MINOR_COUNT);
static struct inode character_inode;   /* misc drivers take an inode but never read it */

/* uhid's input reports reach native evdev, which still relies on the kernel lock (KLOCK-1 stage 7). */
static bool character_needs_kernel_lock(const struct miscdevice *misc)
{
    return !strcmp(misc->name, "uhid");
}

int misc_register(struct miscdevice *misc)
{
    if (misc->minor == MISC_DYNAMIC_MINOR) {
        unsigned long slot = find_first_zero_bit(dynamic_minors, DYNAMIC_MINOR_COUNT);
        if (slot >= DYNAMIC_MINOR_COUNT)
            return -EBUSY;
        set_bit(slot, dynamic_minors);
        misc->minor = DYNAMIC_MINOR_FIRST + slot;
    }
    linux_compatibility_character_node_t node = { misc->nodename ?: misc->name, MISC_MAJOR_NUMBER, misc->minor,
                                                   !character_needs_kernel_lock(misc) };
    misc->this_device = linux_compatibility_character_register(&node, misc);
    if (!misc->this_device) {
        pr_err("misc %s: cannot create the device node\n", misc->name);
        return -ENOMEM;
    }
    pr_info("misc %s: /dev/%s registered (%d:%d)\n", misc->name, misc->nodename ?: misc->name, MISC_MAJOR_NUMBER, misc->minor);
    return 0;
}

void misc_deregister(struct miscdevice *misc)
{
    linux_compatibility_character_unregister(misc->this_device);
    misc->this_device = NULL;
    if (misc->minor >= DYNAMIC_MINOR_FIRST && misc->minor < DYNAMIC_MINOR_FIRST + DYNAMIC_MINOR_COUNT)
        clear_bit(misc->minor - DYNAMIC_MINOR_FIRST, dynamic_minors);
}

int nonseekable_open(struct inode *inode, struct file *file)
{
    (void)inode;
    file->f_mode &= ~(FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE);
    return 0;
}

int stream_open(struct inode *inode, struct file *file)
{
    (void)inode;
    file->f_mode &= ~(FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE | FMODE_ATOMIC_POS);
    file->f_mode |= FMODE_STREAM;
    return 0;
}

static struct character_file *character_file_of(void *file)
{
    return container_of((struct file *)file, struct character_file, file);
}

/* Linux misc_open: private_data is the miscdevice until the driver's open replaces it. */
static int character_open(void *device, int file_flags, void *poll_queue, void **file)
{
    struct miscdevice *misc = device;
    struct character_file *character = kzalloc(sizeof(*character), GFP_KERNEL);
    if (!character)
        return -ENOMEM;
    character->file.f_op = misc->fops;
    character->file.f_flags = file_flags | O_RDWR;
    character->file.f_mode = FMODE_READ | FMODE_WRITE | FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE;
    character->file.private_data = misc;
    poll_forward_initialize(&character->forward, poll_queue);
    int result = misc->fops->open ? misc->fops->open(&character_inode, &character->file) : 0;
    if (result) {
        kfree(character);
        return result;
    }
    *file = &character->file;
    return 0;
}

static long character_read(void *opened, void *buffer, unsigned long length)
{
    struct file *file = opened;
    loff_t position = 0;
    if (file->f_op->read) {
        struct linux_compatibility_kernel_buffer range;
        linux_compatibility_kernel_buffer_enter(&range, buffer, length);
        long result = file->f_op->read(file, (char __user __force *)buffer, length, &position);
        linux_compatibility_kernel_buffer_leave(&range);
        return result;
    }
    if (!file->f_op->read_iter)
        return -EINVAL;
    struct kvec vector = { buffer, length };
    struct kiocb control = { .ki_filp = file, .ki_flags = iocb_flags(file) };
    struct iov_iter iterator;
    iov_iter_kvec(&iterator, ITER_DEST, &vector, 1, length);
    return file->f_op->read_iter(&control, &iterator);
}

static long character_write(void *opened, const void *buffer, unsigned long length)
{
    struct file *file = opened;
    loff_t position = 0;
    if (file->f_op->write) {
        struct linux_compatibility_kernel_buffer range;
        linux_compatibility_kernel_buffer_enter(&range, (void *)buffer, length);
        long result = file->f_op->write(file, (const char __user __force *)buffer, length, &position);
        linux_compatibility_kernel_buffer_leave(&range);
        return result;
    }
    if (!file->f_op->write_iter)
        return -EINVAL;
    struct kvec vector = { (void *)buffer, length };
    struct kiocb control = { .ki_filp = file, .ki_flags = iocb_flags(file) };
    struct iov_iter iterator;
    iov_iter_kvec(&iterator, ITER_SOURCE, &vector, 1, length);
    return file->f_op->write_iter(&control, &iterator);
}

static unsigned int character_poll(void *opened)
{
    struct character_file *character = character_file_of(opened);
    if (!character->file.f_op->poll)
        return DEFAULT_POLLMASK;
    struct poll_forward_table table;
    poll_forward_table_initialize(&table, &character->forward);
    return character->file.f_op->poll(&character->file, &table.table);
}

static long character_ioctl(struct file *file, unsigned int request, unsigned long argument)
{
    return file->f_op->unlocked_ioctl ? file->f_op->unlocked_ioctl(file, request, argument) : -ENOTTY;
}

static int character_release(void *opened)
{
    struct character_file *character = character_file_of(opened);
    poll_forward_detach(&character->forward);
    if (character->file.f_op->release)
        character->file.f_op->release(&character_inode, &character->file);
    kfree(character);
    return 0;
}

/* ── Bridge entry points: every call runs as a Linux task ────────────────────────────────────────── */

int linux_compatibility_character_open(void *device, int file_flags, void *poll_queue, void **file)
{
    return LINUX_COMPATIBILITY_CALL(character_open(device, file_flags, poll_queue, file), -ENOMEM);
}

long linux_compatibility_character_read(void *file, void *buffer, unsigned long length)
{
    return LINUX_COMPATIBILITY_CALL(character_read(file, buffer, length), -ENOMEM);
}

long linux_compatibility_character_write(void *file, const void *buffer, unsigned long length)
{
    return LINUX_COMPATIBILITY_CALL(character_write(file, buffer, length), -ENOMEM);
}

unsigned int linux_compatibility_character_poll(void *file)
{
    return LINUX_COMPATIBILITY_CALL(character_poll(file), (unsigned int)EPOLLERR);
}

long linux_compatibility_character_ioctl(void *file, unsigned int request, unsigned long argument)
{
    return LINUX_COMPATIBILITY_CALL(character_ioctl(file, request, argument), -ENOMEM);
}

/* A release that finds no task leaks the file rather than run Linux code without "current". */
void linux_compatibility_character_release(void *file)
{
    LINUX_COMPATIBILITY_CALL(character_release(file), 0);
}

/* The input core reserves its major here; its devices reach userspace through native evdev (input.c) instead. */
int register_chrdev_region(dev_t first, unsigned int count, const char *name)
{
    (void)first, (void)count, (void)name;
    return 0;
}

void unregister_chrdev_region(dev_t first, unsigned int count)
{
    (void)first, (void)count;
}
