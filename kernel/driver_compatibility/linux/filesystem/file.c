/* kernel/driver_compatibility/linux/filesystem/file.c — Linux files: struct file, inodes, pseudo filesystems, character devices and descriptors (see docs/drivers/linux-driver-compatibility.md, "Files and device nodes"). */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fs_context.h>
#include <linux/pseudo_fs.h>
#include <linux/mount.h>
#include <linux/anon_inodes.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/xarray.h>
#include <linux/kdev_t.h>
#include <linux/dcache.h>
#include <linux/pagemap.h>
#include <linux/blk_types.h>
#include <linux/uio.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"
#include "driver_compatibility/linux/device_bridge.h"
#include "driver_compatibility/linux/system_call/user_access.h"

#define CHARACTER_MAJOR_DYNAMIC_FIRST  254   /* fs/char_dev.c: dynamic majors 254..234, then 511..384 */
#define CHARACTER_MAJOR_DYNAMIC_LAST   234
#define CHARACTER_MAJOR_EXTENDED_FIRST 511
#define CHARACTER_MAJOR_EXTENDED_LAST  384

struct shim_mount {
    struct vfsmount    mount;
    struct super_block super;
};

/* What the shim keeps next to each struct file. */
struct shim_file {
    struct file      file;
    struct list_head poll_hooks;
    void            *poll_queue;   /* the poll queue of the file's descriptors (a linux_wait_queue_t), NULL before fd_install */
};

/* A Linux wait queue a poll registered on; its wakes reach the poll queue of the file's descriptors. */
struct poll_hook {
    struct list_head         entry;
    struct wait_queue_entry  wait;
    struct wait_queue_head  *queue;
    struct shim_file        *file;
};

/* One registered character device major (register_chrdev): its minors open through operations. */
struct character_region {
    unsigned int                  first_minor;
    unsigned int                  count;
    const struct file_operations *operations;
};

static DEFINE_XARRAY(character_regions);   /* by major */
static struct super_block character_super;
static struct vfsmount *anonymous_mount;
static struct inode *anonymous_inode;
static unsigned int last_inode_number;

static struct shim_file *shim_file_of(struct file *file)
{
    return container_of(file, struct shim_file, file);
}

unsigned int get_next_ino(void)
{
    return ++last_inode_number;
}

struct pseudo_fs_context *init_pseudo(struct fs_context *context, unsigned long magic)
{
    struct pseudo_fs_context *pseudo = kzalloc(sizeof(*pseudo), GFP_KERNEL);
    if (pseudo) {
        pseudo->magic = magic;
        context->fs_private = pseudo;
    }
    return pseudo;
}

/* A pseudo filesystem is only its superblock: the magic, operations and default dentry operations of init_pseudo. */
struct vfsmount *kern_mount(struct file_system_type *type)
{
    struct fs_context context = { .fs_type = type, .purpose = FS_CONTEXT_FOR_MOUNT };
    struct shim_mount *mount = kzalloc(sizeof(*mount), GFP_KERNEL);
    if (!mount)
        return ERR_PTR(-ENOMEM);
    int error = type->init_fs_context ? type->init_fs_context(&context) : 0;
    struct pseudo_fs_context *pseudo = context.fs_private;
    if (!error && pseudo) {
        mount->super.s_magic = pseudo->magic;
        mount->super.s_op = pseudo->ops;
        mount->super.__s_d_op = pseudo->dops;
    }
    kfree(pseudo);
    if (error) {
        kfree(mount);
        return ERR_PTR(error);
    }
    mount->super.s_type = type;
    mount->mount.mnt_sb = &mount->super;
    return &mount->mount;
}

void kern_unmount(struct vfsmount *mount)
{
    if (!IS_ERR_OR_NULL(mount))
        kfree(container_of(mount, struct shim_mount, mount));
}

int simple_pin_fs(struct file_system_type *type, struct vfsmount **mount, int *count)
{
    if (!*mount) {
        struct vfsmount *created = kern_mount(type);
        if (IS_ERR(created))
            return PTR_ERR(created);
        *mount = created;
    }
    ++*count;
    return 0;
}

void simple_release_fs(struct vfsmount **mount, int *count)
{
    if (--*count)
        return;
    kern_unmount(*mount);
    *mount = NULL;
}

static void address_space_initialize(struct address_space *mapping, struct inode *inode)
{
    mapping->host = inode;
    xa_init_flags(&mapping->i_pages, XA_FLAGS_LOCK_IRQ | XA_FLAGS_ACCOUNT);
    init_rwsem(&mapping->invalidate_lock);
    init_rwsem(&mapping->i_mmap_rwsem);
    mapping->i_mmap = RB_ROOT_CACHED;
    spin_lock_init(&mapping->i_private_lock);
    INIT_LIST_HEAD(&mapping->i_private_list);
    mapping_set_gfp_mask(mapping, GFP_HIGHUSER_MOVABLE);
}

struct inode *linux_compatibility_inode_create(struct super_block *super)
{
    struct inode *inode = kzalloc(sizeof(*inode), GFP_KERNEL);
    if (!inode)
        return NULL;
    inode->i_sb = super;
    atomic_set(&inode->i_count, 1);
    inode->i_ino = get_next_ino();
    spin_lock_init(&inode->i_lock);
    inode->i_mapping = &inode->i_data;
    address_space_initialize(&inode->i_data, inode);
    return inode;
}

struct inode *alloc_anon_inode(struct super_block *super)
{
    struct inode *inode = linux_compatibility_inode_create(super);
    if (!inode)
        return ERR_PTR(-ENOMEM);
    inode->i_mode = S_IRUSR | S_IWUSR;
    inode->i_flags |= S_PRIVATE | S_ANON_INODE;
    return inode;
}

void ihold(struct inode *inode)
{
    atomic_inc(&inode->i_count);
}

void iput(struct inode *inode)
{
    if (!inode || !atomic_dec_and_test(&inode->i_count))
        return;
    const struct super_operations *operations = inode->i_sb ? inode->i_sb->s_op : NULL;
    if (operations && operations->evict_inode)
        operations->evict_inode(inode);
    kfree(inode);
}

/* fs/d_path.c: the name /proc/<pid>/fd shows for a pseudo file. */
char *dynamic_dname(char *buffer, int length, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int size = vsnprintf(NULL, 0, format, arguments);
    va_end(arguments);
    if (size + 1 > length)
        return ERR_PTR(-ENAMETOOLONG);
    buffer += length - size - 1;
    va_start(arguments, format);
    vsnprintf(buffer, size + 1, format, arguments);
    va_end(arguments);
    return buffer;
}

static struct dentry *pseudo_dentry_create(struct super_block *super, struct inode *inode, const char *name)
{
    struct dentry *dentry = kzalloc(sizeof(*dentry), GFP_KERNEL);
    char *copy = kstrdup(name, GFP_KERNEL);
    if (!dentry || !copy) {
        kfree(dentry);
        kfree(copy);
        return NULL;
    }
    dentry->__d_name = (struct qstr)QSTR_INIT((const unsigned char *)copy, strlen(copy));
    dentry->d_sb = super;
    dentry->d_op = super->__s_d_op;
    dentry->d_inode = inode;
    dentry->d_lockref.count = 1;
    return dentry;
}

static void pseudo_dentry_free(struct dentry *dentry)
{
    if (dentry->d_op && dentry->d_op->d_release)
        dentry->d_op->d_release(dentry);
    iput(dentry->d_inode);
    kfree(dentry->d_name.name);
    kfree(dentry);
}

/* After open too: misc_open replaces the operations. */
static void file_access_modes_set(struct file *file)
{
    if (file->f_op->read || file->f_op->read_iter)
        file->f_mode |= FMODE_CAN_READ;
    if (file->f_op->write || file->f_op->write_iter)
        file->f_mode |= FMODE_CAN_WRITE;
}

static struct file *file_create(const struct file_operations *operations, unsigned int flags)
{
    struct shim_file *shim = kzalloc(sizeof(*shim), GFP_KERNEL);
    if (!shim)
        return ERR_PTR(-ENOMEM);
    struct file *file = &shim->file;
    INIT_LIST_HEAD(&shim->poll_hooks);
    spin_lock_init(&file->f_lock);
    mutex_init(&file->f_pos_lock);
    file_ref_init(&file->f_ref, 1);
    file->f_flags = flags;
    file->f_mode = OPEN_FMODE(flags) | FMODE_OPENED;
    file->f_op = operations;
    file_access_modes_set(file);
    return file;
}

/* The file takes over the caller's inode reference, as d_instantiate does. */
struct file *alloc_file_pseudo(struct inode *inode, struct vfsmount *mount, const char *name, int flags,
                               const struct file_operations *operations)
{
    struct file *file = file_create(operations, flags);
    if (IS_ERR(file))
        return file;
    struct dentry *dentry = pseudo_dentry_create(mount->mnt_sb, inode, name);
    if (!dentry) {
        kfree(shim_file_of(file));
        return ERR_PTR(-ENOMEM);
    }
    file->__f_path.mnt = mount;
    file->__f_path.dentry = dentry;
    file->f_inode = inode;
    file->f_mapping = inode->i_mapping;
    return file;
}

/* fs/anon_inodes.c: every anonymous file shares one inode. */
struct file *anon_inode_getfile(const char *name, const struct file_operations *operations, void *private_data, int flags)
{
    if (!anonymous_mount) {
        static struct file_system_type anonymous_type = { .name = "anon_inodefs" };
        struct vfsmount *mount = kern_mount(&anonymous_type);
        struct inode *inode = IS_ERR(mount) ? ERR_CAST(mount) : alloc_anon_inode(mount->mnt_sb);
        if (IS_ERR(inode)) {
            kern_unmount(mount);
            return ERR_CAST(inode);
        }
        anonymous_mount = mount;
        anonymous_inode = inode;
    }
    ihold(anonymous_inode);
    struct file *file = alloc_file_pseudo(anonymous_inode, anonymous_mount, name, flags & (O_ACCMODE | O_NONBLOCK),
                                          operations);
    if (IS_ERR(file)) {
        iput(anonymous_inode);
        return file;
    }
    file->private_data = private_data;
    return file;
}

static void poll_hooks_remove(struct shim_file *shim)
{
    struct poll_hook *hook, *next;
    list_for_each_entry_safe(hook, next, &shim->poll_hooks, entry) {
        remove_wait_queue(hook->queue, &hook->wait);
        kfree(hook);
    }
}

/* fs/file_table.c __fput: the driver's release first, then the dentry (dma-buf frees its buffer there) and inode. */
static void file_free(struct file *file)
{
    struct shim_file *shim = shim_file_of(file);
    poll_hooks_remove(shim);
    if (file->f_op && file->f_op->release)
        file->f_op->release(file->f_inode, file);
    if (file->f_path.dentry)
        pseudo_dentry_free(file->f_path.dentry);
    else
        iput(file->f_inode);
    kfree(shim);
}

/* fs/file.c: the last reference moved the count to FILE_REF_NOREF. */
bool __file_ref_put(file_ref_t *reference, unsigned long count)
{
    if (count == FILE_REF_NOREF)
        return atomic_long_try_cmpxchg_release(&reference->refcnt, (long *)&count, FILE_REF_DEAD);
    if (count > FILE_REF_MAXREF)
        atomic_long_set(&reference->refcnt, FILE_REF_DEAD);
    return false;
}

void fput(struct file *file)
{
    if (file_ref_put(&file->f_ref))
        file_free(file);
}

loff_t noop_llseek(struct file *file, loff_t offset, int whence)
{
    (void)offset;
    (void)whence;
    return file->f_pos;
}

/* Descriptors live in the calling process's OcarinaOs table; a reserved number holds a placeholder until fd_install. */
int get_unused_fd_flags(unsigned int flags)
{
    return linux_compatibility_descriptor_reserve((flags & O_CLOEXEC) != 0);
}

void put_unused_fd(unsigned int descriptor)
{
    linux_compatibility_descriptor_unreserve(descriptor);
}

void fd_install(unsigned int descriptor, struct file *file)
{
    linux_compatibility_descriptor_install(descriptor, file, file->f_flags);
}

struct file *fget(unsigned int descriptor)
{
    return linux_compatibility_descriptor_file(descriptor);
}

static int character_major_find_free(void)
{
    for (unsigned int major = CHARACTER_MAJOR_DYNAMIC_FIRST; major >= CHARACTER_MAJOR_DYNAMIC_LAST; major--)
        if (!xa_load(&character_regions, major))
            return major;
    for (unsigned int major = CHARACTER_MAJOR_EXTENDED_FIRST; major >= CHARACTER_MAJOR_EXTENDED_LAST; major--)
        if (!xa_load(&character_regions, major))
            return major;
    return -EBUSY;
}

/* One region per major; major 0 picks a free dynamic one and returns it, as fs/char_dev.c does. */
int __register_chrdev(unsigned int major, unsigned int first_minor, unsigned int count, const char *name,
                      const struct file_operations *operations)
{
    (void)name;
    int chosen = major ? (int)major : character_major_find_free();
    if (chosen < 0)
        return chosen;
    struct character_region *region = kzalloc(sizeof(*region), GFP_KERNEL);
    if (!region)
        return -ENOMEM;
    *region = (struct character_region){ .first_minor = first_minor, .count = count, .operations = operations };
    int error = xa_insert(&character_regions, chosen, region, GFP_KERNEL);
    if (error) {
        kfree(region);
        return error;
    }
    return major ? 0 : chosen;
}

/* The input core reserves its major here; its devices reach userspace through native evdev (input.c) instead. */
int register_chrdev_region(dev_t first, unsigned int count, const char *name)
{
    (void)first;
    (void)count;
    (void)name;
    return 0;
}

void unregister_chrdev_region(dev_t first, unsigned int count)
{
    (void)first;
    (void)count;
}

void __unregister_chrdev(unsigned int major, unsigned int first_minor, unsigned int count, const char *name)
{
    (void)first_minor;
    (void)count;
    (void)name;
    kfree(xa_erase(&character_regions, major));
}

/* fs/open.c do_dentry_open: a new file with the inode's operations, then their open; it takes over the inode reference, and a failed open is never released. */
static struct file *inode_file_open(struct inode *inode, const char *name, unsigned int flags)
{
    struct file *file = file_create(inode->i_fop, flags);
    struct dentry *dentry = IS_ERR(file) ? NULL : pseudo_dentry_create(inode->i_sb, inode, name);
    if (!dentry) {
        iput(inode);
        if (IS_ERR(file))
            return file;
        kfree(shim_file_of(file));
        return ERR_PTR(-ENOMEM);
    }
    file->__f_path.dentry = dentry;
    file->f_inode = inode;
    file->f_mapping = inode->i_mapping;
    int error = file->f_op->open ? file->f_op->open(inode, file) : 0;
    if (error) {
        file->f_op = NULL;
        fput(file);
        return ERR_PTR(error);
    }
    file_access_modes_set(file);
    return file;
}

/* fs/char_dev.c chrdev_open: the file gets the operations of the device's region. */
static struct file *character_file_open(const struct character_region *region, dev_t device_number, unsigned int flags)
{
    struct inode *inode = linux_compatibility_inode_create(&character_super);
    if (!inode)
        return ERR_PTR(-ENOMEM);
    inode->i_mode = S_IFCHR | S_IRUGO | S_IWUGO;
    inode->i_rdev = device_number;
    inode->i_fop = region->operations;
    return inode_file_open(inode, "character", flags);
}

/* A second file on an open file's inode (file_clone_open, for DRM leases). */
struct file *dentry_open(const struct path *path, int flags, const struct cred *credentials)
{
    (void)credentials;
    struct inode *inode = d_inode(path->dentry);
    ihold(inode);
    struct file *file = inode_file_open(inode, (const char *)path->dentry->d_name.name, flags);
    if (!IS_ERR(file))
        file->__f_path.mnt = path->mnt;
    return file;
}

struct fd fdget(unsigned int descriptor)
{
    struct file *file = fget(descriptor);
    return file ? CLONED_FD(file) : EMPTY_FD;
}

void inode_set_bytes(struct inode *inode, loff_t bytes)
{
    inode->i_blocks = bytes >> SECTOR_SHIFT;
    inode->i_bytes = bytes & (SECTOR_SIZE - 1);
}

/* kern_unmount frees a pseudo filesystem's superblock itself; there is no anonymous device number to give back. */
void kill_anon_super(struct super_block *super)
{
    (void)super;
}

/* An OcarinaOs device node of a Linux character device was opened. */
int linux_compatibility_character_open(unsigned int major, unsigned int minor, unsigned int flags, void **opened)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    const struct character_region *region = xa_load(&character_regions, major);
    struct file *file = ERR_PTR(-ENXIO);
    if (region && minor >= region->first_minor && minor - region->first_minor < region->count)
        file = character_file_open(region, MKDEV(major, minor), flags);
    linux_compatibility_call_leave(task);
    if (IS_ERR(file))
        return PTR_ERR(file);
    *opened = file;
    return 0;
}

static int poll_hook_wake(struct wait_queue_entry *wait, unsigned int mode, int sync, void *key)
{
    (void)mode;
    (void)sync;
    struct poll_hook *hook = container_of(wait, struct poll_hook, wait);
    if (hook->file->poll_queue)   // a wake without a key (wake_up_interruptible) may mean any event
        linux_compatibility_poll_wake(hook->file->poll_queue, key ? key_to_poll(key) : ~0U);
    return 0;
}

/* poll_wait: the first registration on a queue stays until the file is freed. */
static void poll_hook_add(struct file *file, struct wait_queue_head *queue, struct poll_table_struct *table)
{
    (void)table;
    struct shim_file *shim = shim_file_of(file);
    struct poll_hook *hook;
    list_for_each_entry(hook, &shim->poll_hooks, entry)
        if (hook->queue == queue)
            return;
    hook = kzalloc(sizeof(*hook), GFP_KERNEL);
    if (!hook)
        return;
    init_waitqueue_func_entry(&hook->wait, poll_hook_wake);
    hook->queue = queue;
    hook->file = shim;
    add_wait_queue(queue, &hook->wait);
    list_add(&hook->entry, &shim->poll_hooks);
}

unsigned int linux_compatibility_file_poll(void *opaque)
{
    struct file *file = opaque;
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return EPOLLERR;
    struct poll_table_struct table;
    init_poll_funcptr(&table, poll_hook_add);
    unsigned int mask = file->f_op->poll ? file->f_op->poll(file, &table) : DEFAULT_POLLMASK;
    linux_compatibility_call_leave(task);
    return mask;
}

long linux_compatibility_file_ioctl(void *opaque, unsigned int request, unsigned long argument)
{
    struct file *file = opaque;
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    long result = file->f_op->unlocked_ioctl ? file->f_op->unlocked_ioctl(file, request, argument) : -ENOTTY;
    linux_compatibility_call_leave(task);
    return result;
}

/* The bridge passes kernel memory, so copy_*_user may touch this one buffer for the length of the call. */
static long file_transfer(struct file *file, void *buffer, unsigned long length, bool write)
{
    struct linux_compatibility_kernel_buffer range;
    long result;
    if (write ? file->f_op->write != NULL : file->f_op->read != NULL) {
        linux_compatibility_kernel_buffer_enter(&range, buffer, length);
        result = write ? file->f_op->write(file, (const char __user __force *)buffer, length, &file->f_pos)
                       : file->f_op->read(file, (char __user __force *)buffer, length, &file->f_pos);
        linux_compatibility_kernel_buffer_leave(&range);
        return result;
    }
    ssize_t (*transfer_iter)(struct kiocb *control, struct iov_iter *iterator) = write ? file->f_op->write_iter
                                                                                      : file->f_op->read_iter;
    if (!transfer_iter)
        return -EINVAL;
    struct kvec vector = { buffer, length };
    struct kiocb control = { .ki_filp = file, .ki_flags = iocb_flags(file), .ki_pos = file->f_pos };
    struct iov_iter iterator;
    iov_iter_kvec(&iterator, write ? ITER_SOURCE : ITER_DEST, &vector, 1, length);
    result = transfer_iter(&control, &iterator);
    file->f_pos = control.ki_pos;
    return result;
}

static long file_call_transfer(struct file *file, void *buffer, unsigned long length, int nonblocking, bool write)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    file->f_flags = nonblocking ? file->f_flags | O_NONBLOCK : file->f_flags & ~O_NONBLOCK;
    long result = file_transfer(file, buffer, length, write);
    linux_compatibility_call_leave(task);
    return result;
}

long linux_compatibility_file_read(void *file, void *buffer, unsigned long length, int nonblocking)
{
    return file_call_transfer(file, buffer, length, nonblocking, false);
}

long linux_compatibility_file_write(void *file, const void *buffer, unsigned long length, int nonblocking)
{
    return file_call_transfer(file, (void *)buffer, length, nonblocking, true);
}

void linux_compatibility_file_get(void *file)
{
    get_file(file);
}

void linux_compatibility_file_put(void *file)
{
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return;   // a leaked file is safer than a release without a task
    fput(file);
    linux_compatibility_call_leave(task);
}

void **linux_compatibility_file_poll_queue(void *file)
{
    return &shim_file_of(file)->poll_queue;
}
