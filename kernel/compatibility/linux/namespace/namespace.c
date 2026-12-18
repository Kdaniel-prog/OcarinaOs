#include "compatibility/linux/cgroup/cgroup.h"
#include "namespace.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "compatibility/linux/file/fd.h"
#include "mm/heap/heap.h"
#include "lib/text/format.h"
#include "lib/text/text.h"
#include "vfs/cache/dentry.h"

#define NSFS_PERMISSIONS 0444
#define LINK_CAPACITY    48

static const namespace_operations_t *const kinds[NAMESPACE_KIND_COUNT] = {
    [NAMESPACE_UTS] = &uts_namespace_operations,
    [NAMESPACE_IPC] = &ipc_namespace_operations,
};

static namespace_t *initial[NAMESPACE_KIND_COUNT];
static uint64_t next_inode = 0xF0000000ULL;   /* above the Linux numbers of the boot namespaces */

/* ── Objects ─────────────────────────────────────────────────────────── */

namespace_t *namespace_allocate(uint64_t size, const namespace_operations_t *operations) {
    namespace_t *namespace = kmalloc(size);
    if (!namespace) return NULL;
    memory_set(namespace, 0, size);
    namespace->operations = operations;
    namespace->inode = __atomic_fetch_add(&next_inode, 1, __ATOMIC_RELAXED);
    namespace->reference_count = 1;
    return namespace;
}

namespace_t *namespace_retain(namespace_t *namespace) {
    if (namespace) __atomic_add_fetch(&namespace->reference_count, 1, __ATOMIC_RELAXED);
    return namespace;
}

void namespace_release(namespace_t *namespace) {
    if (namespace && __atomic_sub_fetch(&namespace->reference_count, 1, __ATOMIC_ACQ_REL) == 0) namespace->operations->destroy(namespace);
}

/* The boot namespaces exist from the first process on and are never freed. */
static namespace_t *initial_namespace(int kind) {
    if (!initial[kind]) {
        initial[kind] = kinds[kind]->create(NULL);
        if (initial[kind]) {
            initial[kind]->inode = kinds[kind]->initial_inode;
            namespace_retain(initial[kind]);
        }
    }
    return initial[kind];
}

/* ── Process lifetime ────────────────────────────────────────────────── */

void namespace_process_initial(linux_process_t *process) {
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++) process->namespaces[kind] = namespace_retain(initial_namespace(kind));
}

/* A process's namespace pointers change under the process lock: a sibling thread may call setns or unshare meanwhile. */
void namespace_process_forked(linux_process_t *child, const linux_process_t *parent) {
    process_lock_acquire();
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++) child->namespaces[kind] = namespace_retain(parent->namespaces[kind]);
    process_lock_release();
}

void namespace_process_exited(linux_process_t *process) {
    namespace_t *previous[NAMESPACE_KIND_COUNT];
    process_lock_acquire();
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++) {
        previous[kind] = process->namespaces[kind];
        process->namespaces[kind] = NULL;
    }
    process_lock_release();
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++) namespace_release(previous[kind]);
}

static void install(linux_process_t *process, namespace_t *namespace) {
    int kind = namespace->operations->kind;
    process_lock_acquire();
    namespace_t *previous = process->namespaces[kind];
    process->namespaces[kind] = namespace_retain(namespace);
    process_lock_release();
    namespace_release(previous);
}

int namespace_unshare(linux_process_t *process, uint64_t flags) {
    namespace_t *created[NAMESPACE_KIND_COUNT] = { NULL };
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++) {
        if (!(flags & kinds[kind]->clone_flag)) continue;
        created[kind] = kinds[kind]->create(process);
        if (created[kind]) continue;
        for (int made = 0; made < kind; made++) namespace_release(created[made]);
        return -ENOMEM;
    }
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++) {
        if (!created[kind]) continue;
        install(process, created[kind]);
        namespace_release(created[kind]);
    }
    return 0;
}

/* ── nsfs: a file per namespace, as Linux's internal filesystem of that name ── */

static void file_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    namespace_release(vnode->private);
    kfree(vnode);
}

static vnode_ops_t nsfs_operations = { .release = file_release };

static void link_text(const namespace_t *namespace, char *text) {
    format_text(text, LINK_CAPACITY, "%s:[%lu]", namespace->operations->name, namespace->inode);
}

static const namespace_t *file_namespace(const open_file_t *file) {
    return file->vnode && file->vnode->ops == &nsfs_operations ? file->vnode->private : NULL;
}

const char *namespace_kind_name(int kind) { return kinds[kind]->name; }

int namespace_kind_find(const char *name) {
    for (int kind = 0; kind < NAMESPACE_KIND_COUNT; kind++)
        if (text_equal(kinds[kind]->name, name)) return kind;
    return -1;
}

int64_t namespace_link(const linux_process_t *process, int kind, char *buffer, uint64_t size) {
    char text[LINK_CAPACITY];
    process_lock_acquire();
    const namespace_t *namespace = process->namespaces[kind];
    if (namespace) link_text(namespace, text);
    process_lock_release();
    if (!namespace) return -ENOENT;
    uint64_t length = string_length(text);
    if (length > size) length = size;
    memory_copy(buffer, text, length);
    return (int64_t)length;
}

int64_t namespace_file_link(const open_file_t *file, char *buffer, uint64_t size) {
    const namespace_t *namespace = file_namespace(file);
    if (!namespace) return -ENOENT;
    char text[LINK_CAPACITY];
    link_text(namespace, text);
    uint64_t length = string_length(text);
    if (length > size) length = size;
    memory_copy(buffer, text, length);
    return (int64_t)length;
}

/* Every follow makes its own vnode, so the namespace needs no pointer to a file that may outlive it; the inode number is the same. */
int namespace_follow(const linux_process_t *process, int kind, dentry_t **out) {
    process_lock_acquire();
    namespace_t *namespace = namespace_retain(process->namespaces[kind]);
    process_lock_release();
    if (!namespace) return -ENOENT;
    vnode_t *vnode = kmalloc(sizeof(vnode_t));
    if (!vnode) { namespace_release(namespace); return -ENOMEM; }
    memory_set(vnode, 0, sizeof(vnode_t));
    vnode->reference_count = 1;
    vnode->flags = VNODE_FLAG_MODE_SET;
    vnode->type = VFS_TYPE_REG;
    vnode->permissions = NSFS_PERMISSIONS;
    vnode->inode_number = namespace->inode;
    vnode->ops = &nsfs_operations;
    vnode->private = namespace;
    char text[LINK_CAPACITY];
    link_text(namespace, text);
    *out = dentry_allocate(NULL, text, vnode);
    if (*out) return 0;
    namespace_release(namespace);
    kfree(vnode);
    return -ENOMEM;
}

/* ── unshare and setns ───────────────────────────────────────────────── */

static int64_t sys_unshare(uint64_t flags) {
    if (flags & ~(uint64_t)(NAMESPACE_CLONE_FLAGS | CLONE_NEWCGROUP | CLONE_FILES)) return -EINVAL;
    if ((flags & (NAMESPACE_CLONE_FLAGS | CLONE_NEWCGROUP)) && !capable(CAP_SYS_ADMIN)) return -EPERM;
    if ((flags & CLONE_FILES) && linux_files_unshare() < 0) return -ENOMEM;
    int result = namespace_unshare(linux_current_process(), flags);
    if (result || !(flags & CLONE_NEWCGROUP)) return result;
    return cgroup_namespace_unshare(linux_current_process());
}

static int64_t namespace_enter(namespace_t *namespace, int64_t kind_flag) {
    if (!namespace) return -EINVAL;
    if (kind_flag && (uint64_t)(uint32_t)kind_flag != namespace->operations->clone_flag) return -EINVAL;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    install(linux_current_process(), namespace);
    return 0;
}

/* Without the kernel lock: the file reference keeps its namespace alive. */
static int64_t sys_setns(int64_t descriptor, int64_t kind_flag) {
    open_file_t *file = fd_get_call_reference((int)descriptor);
    if (!file) return -EBADF;
    int64_t result = namespace_enter((namespace_t *)file_namespace(file), kind_flag);
    open_file_release(file);
    return result;
}

void linux_register_namespace_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 272, sys_unshare);
    SYSCALL(table, 308, sys_setns);
    uts_namespace_register_syscalls(table);
}
