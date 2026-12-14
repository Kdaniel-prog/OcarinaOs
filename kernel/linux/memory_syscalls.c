#include "task.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/mm/heap.h"
#include <stddef.h>

#define PAGE_MASK (USER_PAGE_SIZE - 1)
#define BRK_LIMIT (1ULL << 30)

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
        if (map_type == MAP_PRIVATE) request.denied_protection = PROT_WRITE;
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

/* Copies user memory to user memory one page at a time through a kernel page; 0 or -ENOMEM/-EFAULT. */
static int user_memory_move(uint64_t destination, uint64_t source, uint64_t length) {
    uint8_t *page = kmalloc(USER_PAGE_SIZE);
    if (!page) return -ENOMEM;
    int result = 0;
    for (uint64_t offset = 0; offset < length && result == 0; offset += USER_PAGE_SIZE) {
        uint64_t chunk = length - offset < USER_PAGE_SIZE ? length - offset : USER_PAGE_SIZE;
        result = copy_from_user(page, source + offset, chunk);
        if (result == 0) result = copy_to_user(destination + offset, page, chunk);
    }
    kfree(page);
    return result;
}

static int64_t sys_mmap(uint64_t address, uint64_t length, uint64_t protection, uint64_t flags,
                        int64_t fd, uint64_t offset) {
    if (!length || (offset & PAGE_MASK)) return -EINVAL;
    if (page_up(length) < length) return -ENOMEM;
    uint64_t map_type = flags & MAP_TYPE;
    if (map_type != MAP_SHARED && map_type != MAP_PRIVATE && map_type != MAP_SHARED_VALIDATE) return -EINVAL;
    address_space_t *space = linux_current_process()->address_space;
    region_request_t request = {
        .address    = address,
        .length     = length,
        .protection = (uint32_t)protection & (PROT_READ | PROT_WRITE | PROT_EXEC),
        .kind       = REGION_ANONYMOUS,
        .fixed      = (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) != 0,
        .no_replace = (flags & MAP_FIXED_NOREPLACE) != 0,
        .grows_down = (flags & MAP_GROWSDOWN) != 0,
    };
    if (flags & MAP_ANONYMOUS) {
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

    open_file_t *file = fd_get(linux_current_process()->files, (int)fd);
    if (!file) return -EBADF;
    vnode_t *vn = file->vnode;
    if (!vn || (file->status_flags & O_PATH)) return -EACCES;
    if (vn->type == VFS_TYPE_DIR) return -ENODEV;
    if ((file->status_flags & O_ACCMODE) == O_WRONLY) return -EACCES;
    if (map_type != MAP_PRIVATE && (protection & PROT_WRITE) && (file->status_flags & O_ACCMODE) != O_RDWR)
        return -EACCES;
    if (map_type != MAP_PRIVATE && (file->status_flags & O_ACCMODE) != O_RDWR) request.denied_protection = PROT_WRITE;
    /* GEM objects and dma-bufs have no private copy: Linux drm_gem_shmem_mmap refuses copy-on-write mappings. */
    int device_memory = vn->ops && (vn->ops->mmap_redirect || (vn->ops->page && !vn->ops->read));
    if (device_memory && map_type == MAP_PRIVATE) return -EINVAL;
    if (vn->ops && vn->ops->mmap_redirect) {
        int error = -EINVAL;
        if (!(vn = vn->ops->mmap_redirect(file, &offset, &error))) return error;
    } else {
        vnode_retain(vn);
    }
    request.vnode       = vn;
    request.file_offset = offset;
    int64_t mapped = device_memory && !buffer_range_valid(vn, offset, length) ? -EINVAL : file_map(space, request, map_type);
    vnode_release(vn);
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
    address_space_t *space = linux_current_process()->address_space;
    if (requested < space->brk_start || requested > space->brk_start + BRK_LIMIT) return (int64_t)space->brk_end;
    uint64_t old_top = page_up(space->brk_end);
    uint64_t new_top = page_up(requested);
    if (new_top > old_top) {
        region_request_t request = {
            .address = old_top, .length = new_top - old_top, .protection = PROT_READ | PROT_WRITE,
            .kind = REGION_ANONYMOUS, .fixed = 1, .no_replace = 1,
        };
        if (address_space_map(space, &request) < 0) return (int64_t)space->brk_end;
    } else if (new_top < old_top) {
        address_space_unmap(space, new_top, old_top - new_top);
    }
    space->brk_end = requested;
    return (int64_t)requested;
}

/* Moves or resizes a mapping; growth is done by mapping a new region and copying the old contents. */
static int64_t sys_mremap(uint64_t old_address, uint64_t old_length, uint64_t new_length, uint64_t flags) {
    if ((old_address & PAGE_MASK) || !new_length || (flags & ~(uint64_t)(MREMAP_MAYMOVE | MREMAP_FIXED)))
        return -EINVAL;
    if (flags & MREMAP_FIXED) return -EINVAL;
    address_space_t *space = linux_current_process()->address_space;
    memory_region_t *region = address_space_find(space, old_address);
    if (!region || region->end < old_address + old_length) return -EFAULT;
    old_length = page_up(old_length);
    new_length = page_up(new_length);
    if (new_length <= old_length) {
        if (new_length < old_length) address_space_unmap(space, old_address + new_length, old_length - new_length);
        return (int64_t)old_address;
    }
    region_request_t request = {
        .address = old_address + old_length, .length = new_length - old_length,
        .protection = region->protection, .kind = REGION_ANONYMOUS, .fixed = 1, .no_replace = 1,
    };
    if (region->kind == REGION_ANONYMOUS && region->end == old_address + old_length &&
        address_space_map(space, &request) >= 0)
        return (int64_t)old_address;
    if (!(flags & MREMAP_MAYMOVE)) return -ENOMEM;
    if (region->kind == REGION_DEVICE) return -EINVAL;
    request.address    = 0;
    request.length     = new_length;
    request.fixed      = 0;
    request.no_replace = 0;
    request.protection = region->protection | PROT_READ | PROT_WRITE;
    int64_t new_address = address_space_map(space, &request);
    if (new_address < 0) return new_address;
    int moved = user_memory_move((uint64_t)new_address, old_address, old_length);
    if (moved < 0) {
        address_space_unmap(space, (uint64_t)new_address, new_length);
        return moved;
    }
    uint32_t protection = region->protection;
    address_space_unmap(space, old_address, old_length);
    address_space_protect(space, (uint64_t)new_address, new_length, protection);
    return new_address;
}

/* MADV_DONTNEED on private anonymous memory must read back as zeros: drop and re-create the range. */
static int64_t sys_madvise(uint64_t address, uint64_t length, uint64_t advice) {
    if (address & PAGE_MASK) return -EINVAL;
    if (advice != MADV_DONTNEED || !length) return 0;
    address_space_t *space = linux_current_process()->address_space;
    memory_region_t *region = address_space_find(space, address);
    if (!region || region->kind != REGION_ANONYMOUS || region->grows_down || region->end < address + page_up(length)) return 0;
    region_request_t request = {
        .address = address, .length = length, .protection = region->protection,
        .kind = REGION_ANONYMOUS, .fixed = 1,
    };
    int64_t result = address_space_map(space, &request);
    return result < 0 ? result : 0;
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

static int64_t sys_accept_memory_hint(void) { return 0; }

void linux_register_memory_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 9,   sys_mmap);
    SYSCALL(table, 10,  sys_mprotect);
    SYSCALL(table, 11,  sys_munmap);
    SYSCALL(table, 12,  sys_brk);
    SYSCALL(table, 25,  sys_mremap);
    SYSCALL(table, 26,  sys_msync);
    SYSCALL(table, 28,  sys_madvise);
    SYSCALL(table, 149, sys_accept_memory_hint);   /* mlock */
    SYSCALL(table, 150, sys_accept_memory_hint);   /* munlock */
}
