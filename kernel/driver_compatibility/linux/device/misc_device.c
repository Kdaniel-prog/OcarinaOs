/* kernel/driver_compatibility/linux/device/misc_device.c — misc devices (/dev/vhci, /dev/uhid) on the shim's character devices, as drivers/char/misc.c (see docs/drivers/linux-driver-compatibility.md, "Files and device nodes"). */
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/bitmap.h>
#include <linux/string.h>
#include <linux/xarray.h>
#include "driver_compatibility/linux/kernel_bridge.h"

#define MISC_MAJOR_NUMBER     10
#define MISC_MINOR_COUNT      256
#define DYNAMIC_MINOR_FIRST   64   /* Linux hands out dynamic minors from here downwards, we upwards: none are fixed there */
#define DYNAMIC_MINOR_COUNT   64

/* One registered misc device and its /dev node; looked up by minor on every open. */
struct misc_entry {
    struct miscdevice *misc;
    void              *node;
};

static DEFINE_XARRAY(misc_entries);
static DECLARE_BITMAP(dynamic_minors, DYNAMIC_MINOR_COUNT);
static bool misc_major_registered;

/* misc_open: the file takes the miscdevice's operations, and private_data is the miscdevice until the driver's open replaces it. */
static int misc_open(struct inode *inode, struct file *file)
{
    struct misc_entry *entry = xa_load(&misc_entries, iminor(inode));
    if (!entry)
        return -ENODEV;
    file->private_data = entry->misc;
    file->f_op = entry->misc->fops;
    return file->f_op->open ? file->f_op->open(inode, file) : 0;
}

static const struct file_operations misc_operations = { .open = misc_open };

/* uhid's input reports reach native evdev, which still relies on the kernel lock (KLOCK-1 stage 7). */
static bool misc_needs_kernel_lock(const struct miscdevice *misc)
{
    return !strcmp(misc->name, "uhid");
}

static int misc_minor_claim(struct miscdevice *misc)
{
    if (misc->minor != MISC_DYNAMIC_MINOR)
        return 0;
    unsigned long slot = find_first_zero_bit(dynamic_minors, DYNAMIC_MINOR_COUNT);
    if (slot >= DYNAMIC_MINOR_COUNT)
        return -EBUSY;
    set_bit(slot, dynamic_minors);
    misc->minor = DYNAMIC_MINOR_FIRST + slot;
    return 0;
}

static void misc_minor_release(struct miscdevice *misc)
{
    if (misc->minor >= DYNAMIC_MINOR_FIRST && misc->minor < DYNAMIC_MINOR_FIRST + DYNAMIC_MINOR_COUNT)
        clear_bit(misc->minor - DYNAMIC_MINOR_FIRST, dynamic_minors);
}

static int misc_major_register(void)
{
    if (misc_major_registered)
        return 0;
    int error = __register_chrdev(MISC_MAJOR_NUMBER, 0, MISC_MINOR_COUNT, "misc", &misc_operations);
    misc_major_registered = !error;
    return error;
}

int misc_register(struct miscdevice *misc)
{
    struct misc_entry *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    int error = entry ? misc_major_register() : -ENOMEM;
    if (!error)
        error = misc_minor_claim(misc);
    if (!error) {
        entry->misc = misc;
        error = xa_insert(&misc_entries, misc->minor, entry, GFP_KERNEL);
        if (error)
            misc_minor_release(misc);
    }
    if (error) {
        kfree(entry);
        return error;
    }
    const linux_compatibility_device_node_t node = {
        .path = misc->nodename ?: misc->name, .class_name = "misc", .major = MISC_MAJOR_NUMBER, .minor = misc->minor,
        .pci_index = -1, .kernel_locked = misc_needs_kernel_lock(misc),
    };
    entry->node = linux_compatibility_device_node_create(&node);
    if (!entry->node)
        pr_warn("misc %s: no /dev/%s node\n", misc->name, node.path);
    return 0;
}

void misc_deregister(struct miscdevice *misc)
{
    struct misc_entry *entry = xa_erase(&misc_entries, misc->minor);
    if (entry && entry->node)
        linux_compatibility_device_node_remove(entry->node);
    kfree(entry);
    misc_minor_release(misc);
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
