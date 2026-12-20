#include "compatibility/linux/process/task.h"
#include "compatibility/linux/memory/reclaim/memory_reclaim.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/reclaim/swap/swap.h"
#include "mm/reclaim/swap/swap_disk.h"
#include "vfs/block_device/block_device_files.h"
#include <stddef.h>

#define PAGE_MASK (USER_PAGE_SIZE - 1)
#define SWAP_FLAG_PREFER        0x8000
#define SWAP_FLAG_PRIORITY_MASK 0x7FFF
#define SWAP_FLAG_DISCARD_ALL   0x70000   /* SWAP_FLAG_DISCARD, _ONCE and _PAGES: accepted, discard is MEM-10 */
#define SWAPOFF_PASSES          4
#define DEVICE_DIRECTORY        "/dev/"

static uint64_t page_up(uint64_t value) { return (value + PAGE_MASK) & ~PAGE_MASK; }

/* Like Linux drm_gem_mmap_obj and dma_buf_mmap_internal: the mapping must fit inside the buffer. */
static int buffer_range_valid(const vnode_t *vn, uint64_t offset, uint64_t length) {
    return offset < vn->size && page_up(length) <= vn->size - offset;
}

/* Maps request.vnode (the caller holds a reference) at request.file_offset as a device, shared or private region. */
static int64_t file_map(address_space_t *space, region_request_t request, uint64_t map_type) {
    vnode_t *vn = request.vnode;
    uint64_t offset = request.file_offset;
    if (vn->ops && vn->ops->mmap_phys) {
        if (map_type == MAP_PRIVATE && (request.protection & PROT_WRITE)) return -EINVAL;   /* device memory has no private copy */
        if (map_type == MAP_PRIVATE) request.write_denied = 1;
        uint64_t mappable_size = 0;
        uint64_t physical = vn->ops->mmap_phys(vn, offset, &mappable_size);
        if (!physical) return -EINVAL;
        if (request.length > mappable_size) request.length = mappable_size;
        request.kind            = REGION_DEVICE;
        request.device_physical = physical;
        return address_space_map(space, &request);
    }
    if (map_type != MAP_PRIVATE && vn->ops && vn->ops->page) {
        request.kind = REGION_FILE_SHARED;
    } else {
        request.kind       = REGION_FILE_PRIVATE;
        request.file_bytes = vn->size > offset ? vn->size - offset : 0;
    }
    return address_space_map(space, &request);
}

/* mmap of an open file; request holds the caller's address, length, protection, flags and file offset. */
static int64_t file_mmap(address_space_t *space, open_file_t *file, region_request_t request, uint64_t map_type) {
    vnode_t *vn = file->vnode;
    if (!vn || (file->status_flags & O_PATH)) return -EACCES;
    if (vn->type == VFS_TYPE_DIR) return -ENODEV;
    if ((file->status_flags & O_ACCMODE) == O_WRONLY) return -EACCES;
    request.write_denied = map_type != MAP_PRIVATE && (file->status_flags & O_ACCMODE) != O_RDWR;
    if (request.write_denied && (request.protection & PROT_WRITE)) return -EACCES;
    if (map_type != MAP_PRIVATE && (vn->seals & (VNODE_SEAL_WRITE | VNODE_SEAL_FUTURE_WRITE))) {
        if (request.protection & PROT_WRITE) return -EPERM;
        request.write_denied = 1;   /* Linux clears VM_MAYWRITE: mprotect cannot add PROT_WRITE later */
    }
    /* GEM objects and dma-bufs have no private copy: Linux drm_gem_shmem_mmap refuses copy-on-write mappings. */
    int device_memory = vn->ops && (vn->ops->mmap_redirect || (vn->ops->page && !vn->ops->read));
    if (device_memory && map_type == MAP_PRIVATE) return -EINVAL;
    uint64_t offset = request.file_offset;
    if (vn->ops && vn->ops->mmap_redirect) {
        int error = -EINVAL;
        if (!(vn = vn->ops->mmap_redirect(file, &offset, request.length, &error))) return error;
    } else {
        vnode_retain(vn);
    }
    request.vnode       = vn;
    request.file_offset = offset;
    int64_t mapped = device_memory && !buffer_range_valid(vn, offset, request.length) ? -EINVAL : file_map(space, request, map_type);
    vnode_release(vn);
    return mapped;
}

static int64_t sys_mmap(uint64_t address, uint64_t length, uint64_t protection, uint64_t flags,
                        int64_t fd, uint64_t offset) {
    if (!length || (offset & PAGE_MASK)) return -EINVAL;
    if (page_up(length) < length) return -ENOMEM;
    uint64_t map_type = flags & MAP_TYPE;
    if (map_type != MAP_SHARED && map_type != MAP_PRIVATE && map_type != MAP_SHARED_VALIDATE) return -EINVAL;
    address_space_t *space = linux_current_process()->address_space;
    region_request_t request = {
        .address     = address,
        .length      = length,
        .protection  = (uint32_t)protection & (PROT_READ | PROT_WRITE | PROT_EXEC),
        .kind        = REGION_ANONYMOUS,
        .file_offset = offset,
        .fixed       = (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) != 0,
        .no_replace  = (flags & MAP_FIXED_NOREPLACE) != 0,
        .grows_down  = (flags & MAP_GROWSDOWN) != 0,
        .no_reserve  = (flags & MAP_NORESERVE) != 0,
    };
    if (flags & MAP_ANONYMOUS) {
        request.file_offset = 0;
        if (map_type != MAP_PRIVATE) {
            vnode_t *backing = ramfs_create_anonymous_file();
            if (!backing) return -ENOMEM;
            request.kind  = REGION_FILE_SHARED;
            request.vnode = backing;
            int64_t mapped = address_space_map(space, &request);
            vnode_release(backing);
            return mapped;
        }
        return address_space_map(space, &request);
    }
    open_file_t *file = fd_get_call_reference((int)fd);   /* a driver's mmap operation runs under the kernel lock */
    if (!file) return -EBADF;
    int64_t mapped = file_mmap(space, file, request, map_type);
    open_file_release(file);
    return mapped;
}

static int64_t sys_munmap(uint64_t address, uint64_t length) {
    if (!length) return -EINVAL;
    return address_space_unmap(linux_current_process()->address_space, address, length);
}

static int64_t sys_mprotect(uint64_t address, uint64_t length, uint64_t protection) {
    if (protection & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
    if (!length) return (address & PAGE_MASK) ? -EINVAL : 0;
    return address_space_protect(linux_current_process()->address_space, address, length, (uint32_t)protection);
}

static int64_t sys_brk(uint64_t requested) {
    return (int64_t)address_space_set_break(linux_current_process()->address_space, requested);
}

/* Moves or resizes a mapping with its pages; shared and file mappings stay what they are. */
static int64_t sys_mremap(uint64_t old_address, uint64_t old_length, uint64_t new_length, uint64_t flags,
                          uint64_t new_address) {
    if ((old_address & PAGE_MASK) || (flags & ~(uint64_t)(MREMAP_MAYMOVE | MREMAP_FIXED))) return -EINVAL;
    if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)) return -EINVAL;
    remap_request_t request = {
        .old_address = old_address, .old_length = old_length, .new_length = new_length, .new_address = new_address,
        .may_move = (flags & MREMAP_MAYMOVE) != 0, .fixed = (flags & MREMAP_FIXED) != 0,
    };
    return address_space_remap(linux_current_process()->address_space, &request);
}

/* MADV_DONTNEED drops the pages of every region in the range (private memory reads back as zeros or file data);
   MADV_FREE lets reclaim take clean private anonymous pages. Other advice is accepted and ignored. */
static int64_t sys_madvise(uint64_t address, uint64_t length, uint64_t advice) {
    if (address & PAGE_MASK) return -EINVAL;
    uint64_t end = page_up(address + length);
    if (end < address || (length && end == address)) return -EINVAL;
    if (end == address) return 0;
    address_space_t *space = linux_current_process()->address_space;
    if (advice == MADV_DONTNEED) return address_space_discard(space, address, end);
    if (advice == MADV_FREE) return address_space_lazy_free(space, address, end);
    return 0;
}

static int64_t lock_range(uint64_t address, uint64_t length, lock_mode_t mode) {
    uint64_t start = address & ~PAGE_MASK, end = page_up(address + length);
    if (end < start) return -ENOMEM;
    return end == start ? 0 : address_space_lock(linux_current_process()->address_space, start, end, mode);
}

static int64_t sys_mlock(uint64_t address, uint64_t length)   { return lock_range(address, length, LOCK_POPULATE); }
static int64_t sys_munlock(uint64_t address, uint64_t length) { return lock_range(address, length, LOCK_NONE); }

static int64_t sys_mlock2(uint64_t address, uint64_t length, uint64_t flags) {
    if (flags & ~(uint64_t)MLOCK_ONFAULT) return -EINVAL;
    return lock_range(address, length, flags ? LOCK_ON_FAULT : LOCK_POPULATE);
}

static int64_t sys_mlockall(uint64_t flags) {
    if (!flags || (flags & ~(uint64_t)(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) || flags == MCL_ONFAULT) return -EINVAL;
    lock_mode_t mode = (flags & MCL_ONFAULT) ? LOCK_ON_FAULT : LOCK_POPULATE;
    return address_space_lock_all(linux_current_process()->address_space, mode, (flags & MCL_CURRENT) != 0,
                                  (flags & MCL_FUTURE) != 0);
}

static int64_t sys_munlockall(void) {
    return address_space_lock_all(linux_current_process()->address_space, LOCK_NONE, 1, 0);
}

/* Linux msync(2): MS_ASYNC only records the dirty pages (they go to disk with the next fsync or sync). */
static int64_t sys_msync(uint64_t address, uint64_t length, uint64_t flags) {
    if ((address & PAGE_MASK) || (flags & ~(uint64_t)(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) ||
        ((flags & MS_ASYNC) && (flags & MS_SYNC)))
        return -EINVAL;
    uint64_t end = page_up(address + length);
    if (end < address) return -ENOMEM;
    if (end == address) return 0;
    return address_space_sync(linux_current_process()->address_space, address, end, (flags & MS_SYNC) != 0);
}


/* The swap name of a path: /dev/<device> for a block device (as Linux shows it in /proc/swaps), else the path itself.
   The device comes with a reference, since a hot-unplug may free it meanwhile; the caller releases it. */
static int swap_name(uint64_t user_path, char *name, block_device_t **device) {
    int result = linux_resolve_path(AT_FDCWD, user_path, name);
    if (result < 0) return result;
    vnode_t *vnode = NULL;
    result = vfs_lookup(name, &vnode);
    *device = NULL;
    if (result < 0) return result;
    *device = block_device_file_device(vnode);
    vnode_release(vnode);
    if (!*device) return -EINVAL;   /* swap files are MEM-6 */
    string_copy(name, DEVICE_DIRECTORY, VFS_PATH_MAX);
    string_copy(name + sizeof(DEVICE_DIRECTORY) - 1, (*device)->name, VFS_PATH_MAX - sizeof(DEVICE_DIRECTORY) + 1);
    return 0;
}

static int64_t sys_swapon(uint64_t path, uint64_t flags) {
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (flags & ~(uint64_t)(SWAP_FLAG_PREFER | SWAP_FLAG_PRIORITY_MASK | SWAP_FLAG_DISCARD_ALL)) return -EINVAL;
    char name[VFS_PATH_MAX];
    block_device_t *device = NULL;
    int result = swap_name(path, name, &device);
    if (result < 0) return result;
    int32_t priority = (flags & SWAP_FLAG_PREFER) ? (int32_t)(flags & SWAP_FLAG_PRIORITY_MASK) : SWAP_PRIORITY_NONE;
    result = swap_disk_open(device, name, priority);
    block_device_release(device);
    return result < 0 ? result : 0;
}

/* Linux try_to_unuse: every page of the area comes back into memory before the area goes. */
static int64_t sys_swapoff(uint64_t path) {
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    char name[VFS_PATH_MAX];
    block_device_t *device = NULL;
    int result = swap_name(path, name, &device);
    if (result < 0 && result != -ENOENT) return result;   /* /dev/zram0 has no device node */
    if (device) block_device_release(device);   /* the area holds its own reference */
    swap_area_t *area = swap_area_deactivate(name);
    if (!area) return -EINVAL;
    for (int pass = 0; pass < SWAPOFF_PASSES; pass++) {
        result = linux_swap_in_area(swap_area_index(area));
        if (result < 0) break;
        if (swap_area_remove(area) == 0) return 0;
    }
    swap_area_reactivate(area);
    return result < 0 ? result : -EBUSY;
}

void linux_register_memory_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 9,   sys_mmap);
    SYSCALL(table, 10,  sys_mprotect);
    SYSCALL(table, 11,  sys_munmap);
    SYSCALL(table, 12,  sys_brk);
    SYSCALL(table, 25,  sys_mremap);
    SYSCALL(table, 26,  sys_msync);
    SYSCALL(table, 28,  sys_madvise);
    SYSCALL(table, 149, sys_mlock);
    SYSCALL(table, 150, sys_munlock);
    SYSCALL(table, 151, sys_mlockall);
    SYSCALL(table, 152, sys_munlockall);
    SYSCALL(table, 167, sys_swapon);
    SYSCALL(table, 168, sys_swapoff);
    SYSCALL(table, 325, sys_mlock2);
}
