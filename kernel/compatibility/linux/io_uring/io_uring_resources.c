/* kernel/compatibility/linux/io_uring/io_uring_resources.c — fixed files and buffers, provided buffers, eventfd, probe and io_uring_register (Linux io_uring/rsrc.c, kbuf.c, register.c). */
#include "io_uring_private.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"

#define FIXED_FILES_MAXIMUM       (1U << 20)   /* IORING_MAX_FIXED_FILES */
#define FIXED_BUFFERS_MAXIMUM     (1U << 14)   /* IORING_MAX_REG_BUFFERS */
#define FIXED_BUFFER_BYTES        (1ULL << 30)
#define BUFFERS_PER_GROUP         (1U << 16)   /* MAX_BIDS_PER_BGID */
#define PROBE_OPERATIONS_MAXIMUM  256
#define PROBE_SIZE_MAXIMUM        (sizeof(struct io_uring_probe) + OPERATION_COUNT * sizeof(struct io_uring_probe_op))

/* A range of slots to change: files are int32 descriptors at data, buffers are iovecs; tags are optional uint64 values. */
typedef struct resource_update {
    uint32_t offset;
    uint32_t count;
    uint64_t data;
    uint64_t tags;
} resource_update_t;

static void *zeroed_allocate(uint64_t size) {
    void *memory = kmalloc(size);
    if (memory) memory_set(memory, 0, size);
    return memory;
}

/* A tagged resource that is replaced or removed posts a CQE with its tag as user_data (IORING_FEAT_RSRC_TAGS). */
static void tag_post(io_uring_ring_t *ring, uint64_t *tags, uint32_t slot) {
    if (!tags || !tags[slot]) return;
    uint64_t tag = tags[slot];
    tags[slot] = 0;
    io_uring_completion_post(ring, tag, 0, 0);
}

static int tags_prepare(uint64_t **tags, uint32_t count, uint64_t tags_address) {
    if (!tags_address || *tags) return 0;
    *tags = zeroed_allocate((uint64_t)count * sizeof(uint64_t));
    return *tags ? 0 : -ENOMEM;
}

static int tag_get(uint64_t tags_address, uint32_t index, uint64_t *tag) {
    *tag = 0;
    return tags_address && copy_from_user(tag, tags_address + (uint64_t)index * sizeof(uint64_t), sizeof(*tag)) < 0 ? -EFAULT : 0;
}

/* ── Fixed files ─────────────────────────────────────────────────────── */

open_file_t *io_uring_fixed_file(io_uring_ring_t *ring, uint32_t index) {
    return index < ring->fixed_files.count ? ring->fixed_files.files[index] : NULL;
}

static void used_assign(io_uring_file_table_t *table, uint32_t slot, int used) {
    if (used) table->used[slot / 64] |= 1ULL << (slot % 64);
    else table->used[slot / 64] &= ~(1ULL << (slot % 64));
}

/* Puts file (a reference the table takes over, or NULL) into the slot; the old file's tag is posted. */
static void file_slot_replace(io_uring_ring_t *ring, uint32_t slot, open_file_t *file) {
    io_uring_file_table_t *table = &ring->fixed_files;
    open_file_t *previous = table->files[slot];
    table->files[slot] = file;
    used_assign(table, slot, file != NULL);
    if (!previous) return;
    tag_post(ring, table->tags, slot);
    open_file_release(previous);
}

/* The first free slot of the allocation range from the hint on, then from its start: O(range / 64). */
static int64_t file_slot_allocate(io_uring_file_table_t *table) {
    uint32_t start = table->allocation_start, end = table->allocation_end;
    uint32_t from = table->allocation_hint >= start && table->allocation_hint < end ? table->allocation_hint : start;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t slot = pass ? start : from, limit = pass ? from : end;
        while (slot < limit) {
            uint64_t free_bits = ~table->used[slot / 64] >> (slot % 64);
            if (!free_bits) { slot = (slot / 64 + 1) * 64; continue; }
            slot += (uint32_t)__builtin_ctzll(free_bits);
            if (slot >= limit) break;
            table->allocation_hint = slot + 1;
            return slot;
        }
    }
    return -ENFILE;
}

/* A new direct descriptor: slot file_index - 1, or any free slot with IORING_FILE_INDEX_ALLOC (returned). */
int64_t io_uring_fixed_file_install(io_uring_ring_t *ring, open_file_t *file, uint32_t file_index) {
    io_uring_file_table_t *table = &ring->fixed_files;
    int alloc = file_index == IORING_FILE_INDEX_ALLOC;
    int64_t slot = alloc ? file_slot_allocate(table) : (int64_t)file_index - 1;
    if (slot < 0) return slot;
    if ((uint64_t)slot >= table->count) return -EINVAL;
    open_file_retain(file);
    file_slot_replace(ring, (uint32_t)slot, file);
    return alloc ? slot : 0;
}

int64_t io_uring_fixed_file_remove(io_uring_ring_t *ring, uint32_t slot) {
    if (!io_uring_fixed_file(ring, slot)) return -EBADF;
    file_slot_replace(ring, slot, NULL);
    return 0;
}

static void file_table_free(io_uring_file_table_t *table) {
    for (uint32_t slot = 0; slot < table->count; slot++)
        if (table->files[slot]) open_file_release(table->files[slot]);
    kfree(table->files);
    kfree(table->tags);
    kfree(table->used);
    *table = (io_uring_file_table_t){ 0 };
}

/* The open file behind descriptor fd for a slot (a reference), -1 meaning an empty slot. */
static int64_t file_lookup(int32_t fd, open_file_t **file) {
    *file = NULL;
    if (fd == -1) return 0;
    open_file_t *found = fd_get_reference(fd_table_current(), fd);
    if (found && io_uring_is_ring_file(found)) { open_file_release(found); found = NULL; }
    if (!found) return -EBADF;
    *file = found;
    return 0;
}

static int file_table_create(io_uring_file_table_t *table, uint32_t count) {
    uint32_t limit = FIXED_FILES_MAXIMUM < fd_open_limit() ? FIXED_FILES_MAXIMUM : (uint32_t)fd_open_limit();
    if (!count) return -EINVAL;
    if (count > limit) return -EMFILE;
    table->files = zeroed_allocate((uint64_t)count * sizeof(open_file_t *));
    table->used  = zeroed_allocate((uint64_t)((count + 63) / 64) * sizeof(uint64_t));
    if (!table->files || !table->used) { kfree(table->files); kfree(table->used); *table = (io_uring_file_table_t){ 0 }; return -ENOMEM; }
    table->count = table->allocation_end = count;
    return 0;
}

/* IORING_REGISTER_FILES and FILES2: fds_address 0 registers empty slots. */
static int64_t files_register(io_uring_ring_t *ring, uint64_t fds_address, uint32_t count, uint64_t tags_address) {
    io_uring_file_table_t *table = &ring->fixed_files;
    if (table->count) return -EBUSY;
    int error = file_table_create(table, count);
    if (!error) error = tags_prepare(&table->tags, count, tags_address);
    for (uint32_t slot = 0; !error && slot < count; slot++) {
        int32_t fd = -1;
        uint64_t tag;
        open_file_t *file;
        if (fds_address && copy_from_user(&fd, fds_address + (uint64_t)slot * sizeof(fd), sizeof(fd)) < 0) error = -EFAULT;
        if (!error) error = tag_get(tags_address, slot, &tag);
        if (!error) error = (int)file_lookup(fd, &file);
        if (error) break;
        if (!file && tag) { error = -EINVAL; break; }
        table->files[slot] = file;
        used_assign(table, slot, file != NULL);
        if (table->tags) table->tags[slot] = tag;
    }
    if (error) file_table_free(table);
    return error;
}

/* IORING_REGISTER_FILES_UPDATE and FILES_UPDATE2: -1 empties a slot, IORING_REGISTER_FILES_SKIP keeps it; returns the slots done. */
static int64_t files_update(io_uring_ring_t *ring, const resource_update_t *update) {
    io_uring_file_table_t *table = &ring->fixed_files;
    if (!table->count) return -ENXIO;
    if ((uint64_t)update->offset + update->count > table->count) return -EINVAL;
    int64_t error = tags_prepare(&table->tags, table->count, update->tags);
    uint32_t done = 0;
    for (; !error && done < update->count; done++) {
        uint32_t slot = update->offset + done;
        int32_t fd;
        uint64_t tag;
        open_file_t *file;
        if (copy_from_user(&fd, update->data + (uint64_t)done * sizeof(fd), sizeof(fd)) < 0) { error = -EFAULT; break; }
        if (fd == IORING_REGISTER_FILES_SKIP) continue;
        error = tag_get(update->tags, done, &tag);
        if (!error) error = file_lookup(fd, &file);
        if (error) break;
        file_slot_replace(ring, slot, file);
        if (table->tags) table->tags[slot] = tag;
    }
    return done ? (int64_t)done : error;
}

/* ── Fixed buffers ───────────────────────────────────────────────────── */

/* A request holds a reference while it transfers, so unregistering cannot unpin pages under it (Linux io_rsrc_node). */
const io_uring_fixed_buffer_t *io_uring_fixed_buffer_acquire(io_uring_ring_t *ring, uint16_t index) {
    io_uring_buffer_table_t *table = &ring->fixed_buffers;
    io_uring_fixed_buffer_t *buffer = index < table->count ? table->buffers[index] : NULL;
    if (buffer) __atomic_fetch_add(&buffer->references, 1, __ATOMIC_RELAXED);
    return buffer;
}

void io_uring_fixed_buffer_release(const io_uring_fixed_buffer_t *buffer) {
    io_uring_fixed_buffer_t *mutable_buffer = (io_uring_fixed_buffer_t *)buffer;
    if (__atomic_fetch_sub(&mutable_buffer->references, 1, __ATOMIC_ACQ_REL) != 1) return;
    address_space_unpin(buffer->pages, buffer->page_count);
    kfree(mutable_buffer);
}

/* A slot leaves the table: its pages stay pinned until the last request using it is done. */
static void buffer_slot_clear(io_uring_buffer_table_t *table, uint32_t slot) {
    io_uring_fixed_buffer_t *buffer = table->buffers[slot];
    if (!buffer) return;
    table->pinned_pages -= buffer->page_count;
    table->buffers[slot] = NULL;
    io_uring_fixed_buffer_release(buffer);
}

static void buffer_table_free(io_uring_buffer_table_t *table) {
    for (uint32_t slot = 0; slot < table->count; slot++) buffer_slot_clear(table, slot);
    kfree(table->buffers);
    kfree(table->tags);
    *table = (io_uring_buffer_table_t){ 0 };
}

/* An empty entry (no address, no length) is a free slot; a real one must lie in user space and stay below 1 GiB. */
static int buffer_validate(const struct iovec *vector) {
    if (!vector->iov_base) return vector->iov_len ? -EFAULT : 0;
    if (!vector->iov_len || vector->iov_len > FIXED_BUFFER_BYTES || !user_range_valid(vector->iov_base, vector->iov_len)) return -EFAULT;
    return 0;
}

static uint64_t buffer_page_count(const struct iovec *vector) {
    return ((vector->iov_base & (USER_PAGE_SIZE - 1)) + vector->iov_len + USER_PAGE_SIZE - 1) / USER_PAGE_SIZE;
}

/* Linux io_sqe_buffer_register: the pages are pinned for as long as the buffer is registered; an empty entry gives NULL. */
static int buffer_pin(io_uring_buffer_table_t *table, const struct iovec *vector, io_uring_fixed_buffer_t **buffer) {
    *buffer = NULL;
    if (!vector->iov_base) return 0;
    address_space_t *space = linux_current_process()->address_space;
    uint64_t pages = buffer_page_count(vector);
    int error = address_space_pin_allowed(space, (table->pinned_pages + pages) * USER_PAGE_SIZE);
    if (error) return error;
    io_uring_fixed_buffer_t *pinned = kmalloc(sizeof(*pinned) + pages * sizeof(uint64_t));
    if (!pinned) return -ENOMEM;
    *pinned = (io_uring_fixed_buffer_t){ .address = vector->iov_base, .length = vector->iov_len, .page_count = pages, .references = 1 };
    error = address_space_pin(space, vector->iov_base, pages, pinned->pages);
    if (error) { kfree(pinned); return error; }
    table->pinned_pages += pages;
    *buffer = pinned;
    return 0;
}

static int buffer_get(io_uring_buffer_table_t *table, uint64_t address, uint32_t index, io_uring_fixed_buffer_t **buffer) {
    struct iovec vector;
    if (copy_from_user(&vector, address + (uint64_t)index * sizeof(vector), sizeof(vector)) < 0) return -EFAULT;
    int error = buffer_validate(&vector);
    return error ? error : buffer_pin(table, &vector, buffer);
}

/* IORING_REGISTER_BUFFERS and BUFFERS2: iovecs_address 0 registers empty slots. */
static int64_t buffers_register(io_uring_ring_t *ring, uint64_t iovecs_address, uint32_t count, uint64_t tags_address) {
    io_uring_buffer_table_t *table = &ring->fixed_buffers;
    if (table->count) return -EBUSY;
    if (!count || count > FIXED_BUFFERS_MAXIMUM) return -EINVAL;
    table->buffers = zeroed_allocate((uint64_t)count * sizeof(io_uring_fixed_buffer_t *));
    if (!table->buffers) return -ENOMEM;
    table->count = count;
    int error = tags_prepare(&table->tags, count, tags_address);
    for (uint32_t index = 0; !error && index < count; index++) {
        uint64_t tag;
        error = iovecs_address ? buffer_get(table, iovecs_address, index, &table->buffers[index]) : 0;
        if (!error) error = tag_get(tags_address, index, &tag);
        if (!error && table->tags) table->tags[index] = tag;
    }
    if (error) buffer_table_free(table);
    return error;
}

/* IORING_REGISTER_BUFFERS_UPDATE: an empty entry clears the slot; returns the slots done. */
static int64_t buffers_update(io_uring_ring_t *ring, const resource_update_t *update) {
    io_uring_buffer_table_t *table = &ring->fixed_buffers;
    if (!table->count) return -ENXIO;
    if ((uint64_t)update->offset + update->count > table->count) return -EINVAL;
    int64_t error = tags_prepare(&table->tags, table->count, update->tags);
    uint32_t done = 0;
    for (; !error && done < update->count; done++) {
        uint32_t slot = update->offset + done;
        io_uring_fixed_buffer_t *buffer = NULL;
        uint64_t tag;
        error = buffer_get(table, update->data, done, &buffer);
        if (!error) error = tag_get(update->tags, done, &tag);
        if (error) { if (buffer) { table->pinned_pages -= buffer->page_count; io_uring_fixed_buffer_release(buffer); } break; }
        tag_post(ring, table->tags, slot);
        buffer_slot_clear(table, slot);
        table->buffers[slot] = buffer;
        if (table->tags) table->tags[slot] = tag;
    }
    return done ? (int64_t)done : error;
}

/* ── Provided buffers (IORING_OP_PROVIDE_BUFFERS) ────────────────────── */

static io_uring_buffer_group_t *group_find(io_uring_ring_t *ring, uint16_t identifier) {
    io_uring_buffer_group_t key = { .identifier = identifier };
    return (io_uring_buffer_group_t *)balanced_tree_find(&ring->buffer_groups, &key.node);
}

static io_uring_buffer_group_t *group_get(io_uring_ring_t *ring, uint16_t identifier) {
    io_uring_buffer_group_t *group = group_find(ring, identifier);
    if (group) return group;
    group = zeroed_allocate(sizeof(*group));
    if (!group) return NULL;
    group->identifier = identifier;
    balanced_tree_insert(&ring->buffer_groups, &group->node);
    return group;
}

static void group_append(io_uring_buffer_group_t *group, io_uring_provided_buffer_t *buffer) {
    buffer->next = NULL;
    if (group->last) group->last->next = buffer;
    else group->first = buffer;
    group->last = buffer;
}

static io_uring_provided_buffer_t *group_pop(io_uring_buffer_group_t *group) {
    io_uring_provided_buffer_t *buffer = group->first;
    if (!buffer) return NULL;
    group->first = buffer->next;
    if (!group->first) group->last = NULL;
    return buffer;
}

/* The oldest buffer of the group, now owned by the caller; NULL when the group is missing or empty. */
io_uring_provided_buffer_t *io_uring_buffer_select(io_uring_ring_t *ring, uint16_t group) {
    io_uring_buffer_group_t *found = group_find(ring, group);
    return found ? group_pop(found) : NULL;
}

/* A buffer that was selected but not consumed becomes the group's next one again. */
void io_uring_buffer_recycle(io_uring_ring_t *ring, uint16_t group, io_uring_provided_buffer_t *buffer) {
    io_uring_buffer_group_t *found = group_get(ring, group);
    if (!found) { kfree(buffer); return; }
    buffer->next = found->first;
    found->first = buffer;
    if (!found->last) found->last = buffer;
}

/* Linux io_provide_buffers: nbufs buffers of len bytes from addr, identifiers from off on; res is 0. */
int64_t io_uring_buffers_provide(io_uring_ring_t *ring, const struct io_uring_sqe *entry) {
    uint64_t count = (uint32_t)entry->fd, length = entry->len, first = entry->off;
    if (entry->rw_flags || entry->file_index) return -EINVAL;
    if (!count || count > BUFFERS_PER_GROUP || first > UINT16_MAX) return -E2BIG;
    if (!length || first + count > BUFFERS_PER_GROUP) return -EINVAL;
    if (!user_range_valid(entry->addr, count * length)) return -EFAULT;
    io_uring_buffer_group_t *group = group_get(ring, entry->buf_group);
    if (!group) return -ENOMEM;
    uint64_t added = 0;
    for (; added < count; added++) {
        io_uring_provided_buffer_t *buffer = zeroed_allocate(sizeof(*buffer));
        if (!buffer) break;
        buffer->address    = entry->addr + added * length;
        buffer->length     = (uint32_t)length;
        buffer->identifier = (uint16_t)(first + added);
        group_append(group, buffer);
    }
    return added ? 0 : -ENOMEM;
}

/* Linux io_remove_buffers: up to fd buffers leave the group; res is the number removed. */
int64_t io_uring_buffers_remove(io_uring_ring_t *ring, const struct io_uring_sqe *entry) {
    if (entry->rw_flags || entry->addr || entry->len || entry->off || entry->file_index) return -EINVAL;
    uint32_t wanted = (uint32_t)entry->fd;
    if (!wanted || wanted > BUFFERS_PER_GROUP) return -EINVAL;
    io_uring_buffer_group_t *group = group_find(ring, entry->buf_group);
    if (!group) return -ENOENT;
    int64_t removed = 0;
    for (io_uring_provided_buffer_t *buffer; removed < wanted && (buffer = group_pop(group)); removed++) kfree(buffer);
    return removed;
}

static void groups_free(io_uring_ring_t *ring) {
    for (balanced_tree_node_t *node; (node = balanced_tree_first(&ring->buffer_groups)); ) {
        io_uring_buffer_group_t *group = (io_uring_buffer_group_t *)node;
        balanced_tree_remove(&ring->buffer_groups, node);
        for (io_uring_provided_buffer_t *buffer; (buffer = group_pop(group)); ) kfree(buffer);
        kfree(group);
    }
}

/* ── Eventfd ─────────────────────────────────────────────────────────── */

/* IORING_REGISTER_EVENTFD(_ASYNC): one eventfd gets a count for every CQE (Linux io_eventfd_register). */
static int64_t eventfd_register(io_uring_ring_t *ring, uint64_t fd_address, uint32_t count, int asynchronous) {
    int32_t fd;
    if (count != 1) return -EINVAL;
    if (ring->eventfd) return -EBUSY;
    if (copy_from_user(&fd, fd_address, sizeof(fd)) < 0) return -EFAULT;
    open_file_t *file = fd_get_reference(fd_table_current(), fd);
    if (!file) return -EBADF;
    if (!open_file_is_eventfd(file)) { open_file_release(file); return -EINVAL; }
    ring->eventfd       = file;
    ring->eventfd_async = (uint8_t)asynchronous;
    return 0;
}

static int64_t eventfd_unregister(io_uring_ring_t *ring) {
    if (!ring->eventfd) return -ENXIO;
    open_file_release(ring->eventfd);
    ring->eventfd       = NULL;
    ring->eventfd_async = 0;
    return 0;
}

/* ── Probe ───────────────────────────────────────────────────────────── */

/* Linux io_probe: the buffer must be zeroed; every opcode up to the last one this kernel knows is listed with its support bit. */
static int64_t probe(uint64_t argument, uint32_t count) {
    if (!argument || count > PROBE_OPERATIONS_MAXIMUM) return -EINVAL;
    if (count > OPERATION_COUNT) count = OPERATION_COUNT;
    uint64_t size = sizeof(struct io_uring_probe) + (uint64_t)count * sizeof(struct io_uring_probe_op);
    uint64_t storage[(PROBE_SIZE_MAXIMUM + sizeof(uint64_t) - 1) / sizeof(uint64_t)];
    struct io_uring_probe *result = (struct io_uring_probe *)storage;
    if (copy_from_user(result, argument, size) < 0) return -EFAULT;
    for (uint64_t index = 0; index < size; index++)
        if (((const uint8_t *)result)[index]) return -EINVAL;
    result->last_op = OPERATION_COUNT - 1;
    result->ops_len = (uint8_t)count;
    for (uint32_t opcode = 0; opcode < count; opcode++) {
        result->ops[opcode].op    = (uint8_t)opcode;
        result->ops[opcode].flags = io_uring_operations[opcode].issue ? IO_URING_OP_SUPPORTED : 0;
    }
    return copy_to_user(argument, result, size) < 0 ? -EFAULT : 0;
}

/* ── io_uring_register ───────────────────────────────────────────────── */

/* IORING_REGISTER_FILES2 and BUFFERS2: struct io_uring_rsrc_register of exactly sizeof bytes (count). */
static int64_t resource_register(io_uring_ring_t *ring, uint64_t argument, uint32_t size, int buffers) {
    struct io_uring_rsrc_register request;
    if (size != sizeof(request) || copy_from_user(&request, argument, sizeof(request)) < 0) return size != sizeof(request) ? -EINVAL : -EFAULT;
    if (request.resv2 || (request.flags & ~IORING_RSRC_REGISTER_SPARSE)) return -EINVAL;
    if (request.flags & IORING_RSRC_REGISTER_SPARSE) {
        if (request.data || request.tags) return -EINVAL;
    } else if (!request.data) {
        return -EFAULT;
    }
    return buffers ? buffers_register(ring, request.data, request.nr, request.tags) : files_register(ring, request.data, request.nr, request.tags);
}

/* IORING_REGISTER_FILES_UPDATE2 and BUFFERS_UPDATE: struct io_uring_rsrc_update2. */
static int64_t resource_update(io_uring_ring_t *ring, uint64_t argument, uint32_t size, int buffers) {
    struct io_uring_rsrc_update2 request;
    if (size != sizeof(request)) return -EINVAL;
    if (copy_from_user(&request, argument, sizeof(request)) < 0) return -EFAULT;
    if (request.resv || request.resv2) return -EINVAL;
    resource_update_t update = { .offset = request.offset, .count = request.nr, .data = request.data, .tags = request.tags };
    return buffers ? buffers_update(ring, &update) : files_update(ring, &update);
}

/* IORING_REGISTER_FILES_UPDATE: struct io_uring_files_update, count descriptors. */
static int64_t files_update_legacy(io_uring_ring_t *ring, uint64_t argument, uint32_t count) {
    struct io_uring_files_update request;
    if (copy_from_user(&request, argument, sizeof(request)) < 0) return -EFAULT;
    if (request.resv) return -EINVAL;
    return files_update(ring, &(resource_update_t){ .offset = request.offset, .count = count, .data = request.fds });
}

static int64_t file_alloc_range(io_uring_ring_t *ring, uint64_t argument, uint32_t count) {
    struct io_uring_file_index_range range;
    if (count) return -EINVAL;
    if (copy_from_user(&range, argument, sizeof(range)) < 0) return -EFAULT;
    if (range.resv) return -EINVAL;
    io_uring_file_table_t *table = &ring->fixed_files;
    if (!table->count) return -ENXIO;
    if ((uint64_t)range.off + range.len > table->count || !range.len) return -EINVAL;
    table->allocation_start = range.off;
    table->allocation_end   = range.off + range.len;
    table->allocation_hint  = range.off;
    return 0;
}

/* Unregister calls take no argument. */
static int64_t unregister_files(io_uring_ring_t *ring) {
    if (!ring->fixed_files.count) return -ENXIO;
    file_table_free(&ring->fixed_files);
    return 0;
}

static int64_t unregister_buffers(io_uring_ring_t *ring) {
    if (!ring->fixed_buffers.count) return -ENXIO;
    buffer_table_free(&ring->fixed_buffers);
    return 0;
}

/* Opcodes this kernel does not know (SQPOLL affinity, personalities, restrictions, ring-based buffers, ...) return -EINVAL as an older kernel does. */
int64_t io_uring_register_operation(io_uring_ring_t *ring, uint32_t opcode, uint64_t argument, uint32_t count) {
    switch (opcode) {
    case IORING_REGISTER_BUFFERS:         return argument ? buffers_register(ring, argument, count, 0) : -EFAULT;
    case IORING_REGISTER_FILES:           return argument ? files_register(ring, argument, count, 0) : -EFAULT;
    case IORING_UNREGISTER_BUFFERS:       return argument || count ? -EINVAL : unregister_buffers(ring);
    case IORING_UNREGISTER_FILES:         return argument || count ? -EINVAL : unregister_files(ring);
    case IORING_REGISTER_EVENTFD:         return eventfd_register(ring, argument, count, 0);
    case IORING_REGISTER_EVENTFD_ASYNC:   return eventfd_register(ring, argument, count, 1);
    case IORING_UNREGISTER_EVENTFD:       return argument || count ? -EINVAL : eventfd_unregister(ring);
    case IORING_REGISTER_FILES_UPDATE:    return files_update_legacy(ring, argument, count);
    case IORING_REGISTER_PROBE:           return probe(argument, count);
    case IORING_REGISTER_FILES2:          return resource_register(ring, argument, count, 0);
    case IORING_REGISTER_BUFFERS2:        return resource_register(ring, argument, count, 1);
    case IORING_REGISTER_FILES_UPDATE2:   return resource_update(ring, argument, count, 0);
    case IORING_REGISTER_BUFFERS_UPDATE:  return resource_update(ring, argument, count, 1);
    case IORING_REGISTER_FILE_ALLOC_RANGE: return file_alloc_range(ring, argument, count);
    default:                              return -EINVAL;
    }
}

/* The ring file is released: every registered resource goes, without tag CQEs. */
void io_uring_resources_release(io_uring_ring_t *ring) {
    file_table_free(&ring->fixed_files);
    buffer_table_free(&ring->fixed_buffers);
    groups_free(ring);
    if (ring->eventfd) open_file_release(ring->eventfd);
    ring->eventfd = NULL;
}
