/* kernel/compatibility/linux/process/proc/process_filesystem.c — /proc/<pid>, /proc/self and /proc/thread-self on top of the boot ramfs /proc; see docs/kernel/linux-abi.md ("proc"). */
#include "process_filesystem.h"
#include "compatibility/linux/file/filesystem/filesystem_information.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "compatibility/linux/file/fd.h"
#include "compatibility/linux/namespace/namespace.h"
#include "compatibility/linux/process/process_lock.h"
#include "mm/heap/heap.h"
#include "vfs/cache/dentry.h"
#include "vfs/vfs_lock.h"

#define TEXT_CAPACITY          8192
#define ROOT_DYNAMIC_BASE      (1ULL << 32)       /* readdir cursors below it belong to the ramfs entries */
#define ROOT_SELF_CURSOR       ROOT_DYNAMIC_BASE
#define ROOT_THREAD_SELF_CURSOR (ROOT_DYNAMIC_BASE + 1)
#define ROOT_PROCESS_BASE      (1ULL << 33)       /* + the PID of the last process listed */
#define FIRST_ENTRY_CURSOR     2                  /* after "." and ".." */
#define DIRECTORY_PERMISSIONS  0555
#define PRIVATE_DIRECTORY_PERMISSIONS 0500
#define LINK_PERMISSIONS       0777
#define INODE_PROCESS_SHIFT    12
#define INODE_BASE             (1ULL << 40)
#define INODE_DESCRIPTOR_BASE  2048
#define INODE_NAMESPACE_BASE   1024
#define DECIMAL_DIGITS_MAXIMUM 10
#define FD_INFO_CAPACITY       128

typedef enum { DIRECTORY_NONE, DIRECTORY_DESCRIPTORS, DIRECTORY_DESCRIPTOR_INFORMATION, DIRECTORY_THREADS, DIRECTORY_NAMESPACES } directory_kind_t;

#define ENTRY_ACCESS_CHECKED 0x1   /* opening or following it needs ptrace read access to the process */
#define ENTRY_PER_THREAD     0x2   /* also present in /proc/<pid>/task/<tid> */

typedef struct process_entry {
    const char      *name;
    uint16_t         type;
    uint16_t         permissions;
    uint16_t         flags;
    directory_kind_t directory;
    void    (*show)(const process_view_t *view, text_t *text);                          /* under the process lock */
    int64_t (*read)(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length);
    int64_t (*write)(const process_view_t *view, const void *buffer, uint64_t length);  /* under the process lock */
    int64_t (*link)(const process_view_t *view, char *buffer, uint64_t size);
} process_entry_t;

typedef enum { NODE_PROCESS, NODE_ENTRY, NODE_DESCRIPTOR_LINK, NODE_DESCRIPTOR_INFORMATION, NODE_SELF, NODE_THREAD_SELF, NODE_NAMESPACE_LINK } node_kind_t;

typedef struct process_node {
    vnode_t                vnode;
    node_kind_t            kind;
    int32_t                pid, tid;      /* tid 0: the process itself */
    int32_t                descriptor;
    const process_entry_t *entry;
} process_node_t;

static const vnode_ops_t *ramfs_directory_operations;
static vnode_ops_t      root_operations, process_directory_operations, file_operations, link_operations, namespace_link_operations;

/* ── Access and views ───────────────────────────────────────────────── */

int process_may_access(linux_process_t *target) {
    if (linux_current_process() == target) return 1;
    const credentials_t *caller = current_credentials();
    process_lock_acquire();
    const credentials_t *other = linux_process_credentials(target);
    int same = other && caller->fsuid == other->euid && caller->fsuid == other->suid && caller->fsuid == other->uid &&
               caller->fsgid == other->egid && caller->fsgid == other->sgid && caller->fsgid == other->gid;
    process_lock_release();
    return same || capable(CAP_SYS_PTRACE);
}

/* Process lock: threads attach and are freed under it. */
static linux_thread_t *thread_of_process(linux_process_t *process, int32_t tid) {
    linux_thread_t *any = NULL;
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        if (thread->state == THREAD_DEAD || !thread->linux_thread) continue;
        if (tid ? (int32_t)thread->tid == tid : (int32_t)thread->tid == linux_pid(process)) return thread->linux_thread;
        if (!any) any = thread->linux_thread;
    }
    return tid ? NULL : any;
}

/* A reference keeps the process struct past a reap meanwhile (Linux get_pid_task); view_release drops it. */
static int view_resolve(const process_node_t *node, process_view_t *view) {
    process_lock_acquire();
    view->process = linux_process_find_any(node->pid);
    int present = view->process && (!node->tid || thread_of_process(view->process, node->tid));
    if (present) linux_process_hold(view->process);
    process_lock_release();
    view->thread = NULL;
    return present ? 0 : -ESRCH;
}

static void view_release(process_view_t *view) { linux_process_put(view->process); }

/* The view's thread stays valid until view_unlock, since threads are freed under the process lock. */
static void view_lock(const process_node_t *node, process_view_t *view) {
    process_lock_acquire();
    view->thread = thread_of_process(view->process, node->tid);
}

static void view_unlock(process_view_t *view) {
    view->thread = NULL;
    process_lock_release();
}

static int thread_present(const process_view_t *view, int32_t tid) {
    process_lock_acquire();
    int present = thread_of_process(view->process, tid) != NULL;
    process_lock_release();
    return present;
}

/* ── Node construction ──────────────────────────────────────────────── */

static void node_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode)) kfree(vnode->private);
}

static vnode_t *node_create(const vnode_t *parent, const process_node_t *prototype, uint64_t inode_index) {
    process_node_t *node = kmalloc(sizeof(process_node_t));
    if (!node) return NULL;
    *node = *prototype;
    process_lock_acquire();
    linux_process_t *process = linux_process_find_any(node->pid);
    const credentials_t *credentials = process ? linux_process_credentials(process) : NULL;
    node->vnode.uid          = credentials ? credentials->euid : 0;
    node->vnode.gid          = credentials ? credentials->egid : 0;
    process_lock_release();
    node->vnode.flags        = VNODE_FLAG_MODE_SET;
    node->vnode.link_count   = node->vnode.type == VFS_TYPE_DIR ? 2 : 1;
    node->vnode.inode_number = INODE_BASE + ((uint64_t)node->pid << INODE_PROCESS_SHIFT) + inode_index;
    node->vnode.private      = node;
    node->vnode.mount        = parent->mount;
    if (node->vnode.type == VFS_TYPE_DIR) {
        node->vnode.ops = &process_directory_operations;
        node->vnode.flags |= VNODE_FLAG_UNCACHED_NAMES;
    } else {
        node->vnode.ops = node->kind == NODE_NAMESPACE_LINK ? &namespace_link_operations
                        : node->vnode.type == VFS_TYPE_LNK ? &link_operations : &file_operations;
    }
    vnode_retain(&node->vnode);
    return &node->vnode;
}

static vnode_t *process_directory_create(const vnode_t *parent, int32_t pid, int32_t tid) {
    process_node_t prototype = { .kind = NODE_PROCESS, .pid = pid, .tid = tid };
    prototype.vnode.type = VFS_TYPE_DIR;
    prototype.vnode.permissions = DIRECTORY_PERMISSIONS;
    return node_create(parent, &prototype, tid ? (uint64_t)tid & 0x7FF : 0);
}

static vnode_t *entry_create(const vnode_t *parent, const process_node_t *owner, const process_entry_t *entry, uint64_t index) {
    process_node_t prototype = { .kind = NODE_ENTRY, .pid = owner->pid, .tid = owner->tid, .entry = entry };
    prototype.vnode.type = entry->type;
    prototype.vnode.permissions = entry->permissions;
    return node_create(parent, &prototype, index + 1);
}

static vnode_t *descriptor_node_create(const vnode_t *parent, const process_node_t *owner, node_kind_t kind, int32_t descriptor) {
    process_node_t prototype = { .kind = kind, .pid = owner->pid, .tid = owner->tid, .descriptor = descriptor };
    prototype.vnode.type = kind == NODE_DESCRIPTOR_LINK ? VFS_TYPE_LNK : VFS_TYPE_REG;
    prototype.vnode.permissions = kind == NODE_DESCRIPTOR_LINK ? LINK_PERMISSIONS : 0400;
    return node_create(parent, &prototype, INODE_DESCRIPTOR_BASE + (uint64_t)descriptor % INODE_DESCRIPTOR_BASE);
}

static vnode_t *namespace_node_create(const vnode_t *parent, const process_node_t *owner, int kind) {
    process_node_t prototype = { .kind = NODE_NAMESPACE_LINK, .pid = owner->pid, .tid = owner->tid, .descriptor = kind };
    prototype.vnode.type = VFS_TYPE_LNK;
    prototype.vnode.permissions = LINK_PERMISSIONS;
    return node_create(parent, &prototype, INODE_NAMESPACE_BASE + (uint64_t)kind);
}

static vnode_t *self_create(const vnode_t *parent, node_kind_t kind) {
    process_node_t prototype = { .kind = kind };
    prototype.vnode.type = VFS_TYPE_LNK;
    prototype.vnode.permissions = LINK_PERMISSIONS;
    return node_create(parent, &prototype, kind);
}

/* ── Links: exe, cwd, root, fd/N ────────────────────────────────────── */

static int64_t text_link(const char *text, char *buffer, uint64_t size) {
    uint64_t length = string_length(text);
    if (length > size) length = size;
    memory_copy(buffer, text, length);
    return (int64_t)length;
}

/* execve sets the path under the process lock. */
static int64_t link_executable(const process_view_t *view, char *buffer, uint64_t size) {
    process_lock_acquire();
    int64_t result = view->process->zombie ? -ENOENT : text_link(view->process->executable_path, buffer, size);
    process_lock_release();
    return result;
}

/* chdir sets the name under the VFS lock. */
static int64_t link_current_directory(const process_view_t *view, char *buffer, uint64_t size) {
    vfs_lock_acquire();
    int64_t result = view->process->zombie ? -ENOENT : text_link(view->process->current_directory, buffer, size);
    vfs_lock_release();
    return result;
}

static int64_t link_root(const process_view_t *view, char *buffer, uint64_t size) {
    return view->process->zombie ? -ENOENT : text_link("/", buffer, size);
}

/* Files with a name show their path; the others show what they are, as Linux does ("pipe:[id]"). */
static int64_t descriptor_link(const open_file_t *file, char *buffer, uint64_t size) {
    int64_t namespace_length = namespace_file_link(file, buffer, size);
    if (namespace_length >= 0) return namespace_length;
    if (file->dentry || file->anonymous_name) {
        char *path = kmalloc(VFS_PATH_MAX);
        if (!path) return -ENOMEM;
        int64_t result = open_file_path(file, path, VFS_PATH_MAX);
        if (result == 0) result = text_link(path, buffer, size);
        kfree(path);
        return result;
    }
    const char *kind = file->type == VFS_TYPE_SOCK ? "socket" : file->type == VFS_TYPE_FIFO ? "pipe" : "anon_inode";
    char text[48];
    text_t line = TEXT_INITIALIZER(text);
    text_append(&line, kind);
    text_append(&line, ":[");
    text_append_decimal(&line, (uint64_t)(uintptr_t)file->vnode >> 4);
    text_append_character(&line, ']');
    return text_link(text, buffer, size);
}

static void descriptor_information(const open_file_t *file, text_t *text) {
    text_append(text, "pos:\t");
    text_append_decimal(text, file->position);
    text_append(text, "\nflags:\t0");
    text_append_hex_short(text, file->status_flags, 0);
    text_append(text, "\nmnt_id:\t0\n");
}

/* ── The entries of a process directory ─────────────────────────────── */

static int64_t cgroup_entry_read(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length) {
    return cgroup_process_read(view->process, buffer, offset, length);
}

static int64_t mountinfo_entry_read(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length) {
    (void)view;   /* All processes currently share the same mount table. */
    return linux_mountinfo_read(buffer, offset, length);
}

static const process_entry_t entries[] = {
    { "stat",          VFS_TYPE_REG, 0444, ENTRY_PER_THREAD, 0, .show = process_information_stat },
    { "statm",         VFS_TYPE_REG, 0444, ENTRY_PER_THREAD, 0, .show = process_information_statm },
    { "status",        VFS_TYPE_REG, 0444, ENTRY_PER_THREAD, 0, .show = process_information_status },
    { "cmdline",       VFS_TYPE_REG, 0444, ENTRY_PER_THREAD, 0, .read = process_information_cmdline },
    { "comm",          VFS_TYPE_REG, 0644, ENTRY_PER_THREAD, 0, .show = process_information_comm, .write = process_information_comm_write },
    { "environ",       VFS_TYPE_REG, 0400, ENTRY_ACCESS_CHECKED, 0, .read = process_information_environ },
    { "maps",          VFS_TYPE_REG, 0444, ENTRY_ACCESS_CHECKED, 0, .read = process_information_maps },
    { "limits",        VFS_TYPE_REG, 0444, 0, 0, .show = process_information_limits },
    { "oom_score",     VFS_TYPE_REG, 0444, 0, 0, .show = process_information_oom_score },
    { "oom_score_adj", VFS_TYPE_REG, 0644, 0, 0, .show = process_information_oom_score_adjust,
      .write = process_information_oom_score_adjust_write },
    { "cgroup",        VFS_TYPE_REG, 0444, 0, 0, .read = cgroup_entry_read },
    { "mountinfo",     VFS_TYPE_REG, 0444, ENTRY_PER_THREAD, 0, .read = mountinfo_entry_read },
    { "exe",           VFS_TYPE_LNK, LINK_PERMISSIONS, ENTRY_ACCESS_CHECKED, 0, .link = link_executable },
    { "cwd",           VFS_TYPE_LNK, LINK_PERMISSIONS, ENTRY_ACCESS_CHECKED, 0, .link = link_current_directory },
    { "root",          VFS_TYPE_LNK, LINK_PERMISSIONS, ENTRY_ACCESS_CHECKED, 0, .link = link_root },
    { "fd",            VFS_TYPE_DIR, PRIVATE_DIRECTORY_PERMISSIONS, ENTRY_ACCESS_CHECKED | ENTRY_PER_THREAD, .directory = DIRECTORY_DESCRIPTORS },
    { "fdinfo",        VFS_TYPE_DIR, PRIVATE_DIRECTORY_PERMISSIONS, ENTRY_ACCESS_CHECKED | ENTRY_PER_THREAD, .directory = DIRECTORY_DESCRIPTOR_INFORMATION },
    { "ns",            VFS_TYPE_DIR, DIRECTORY_PERMISSIONS, ENTRY_PER_THREAD, .directory = DIRECTORY_NAMESPACES },
    { "task",          VFS_TYPE_DIR, DIRECTORY_PERMISSIONS, 0, .directory = DIRECTORY_THREADS },
};
#define ENTRY_COUNT (sizeof(entries) / sizeof(entries[0]))

static int entry_present(const process_entry_t *entry, const process_node_t *owner) {
    return !owner->tid || (entry->flags & ENTRY_PER_THREAD);
}

static const process_entry_t *entry_named(const process_node_t *owner, const char *name, uint64_t *index) {
    for (uint64_t position = 0; position < ENTRY_COUNT; position++) {
        if (entry_present(&entries[position], owner) && text_equal(entries[position].name, name)) {
            *index = position;
            return &entries[position];
        }
    }
    return NULL;
}

/* ── Names ──────────────────────────────────────────────────────────── */

/* A positive decimal without leading zeros that fits int32. */
static int parse_number(const char *name, int32_t *value) {
    uint64_t length = text_length(name), parsed;
    if (!length || length > DECIMAL_DIGITS_MAXIMUM || (name[0] == '0' && length > 1)) return 0;
    if (!text_parse_decimal(name, length, &parsed) || parsed > INT32_MAX) return 0;
    *value = (int32_t)parsed;
    return 1;
}

static void entry_fill(vfs_directory_entry_t *entry, const char *name, uint16_t type, uint64_t inode_number) {
    text_t text = TEXT_INITIALIZER(entry->name);
    text_append(&text, name);
    entry->type = type;
    entry->inode_number = inode_number;
}

static void number_entry_fill(vfs_directory_entry_t *entry, int64_t number, uint16_t type, uint64_t inode_number) {
    char digits[16];
    text_t text = TEXT_INITIALIZER(digits);
    text_append_decimal(&text, (uint64_t)number);
    entry_fill(entry, digits, type, inode_number);
}

/* "." and ".." for cursors 0 and 1. */
static int dot_entries(const vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    if (*cursor >= FIRST_ENTRY_CURSOR) return 0;
    entry_fill(entry, *cursor ? ".." : ".", VFS_TYPE_DIR, directory->inode_number);
    (*cursor)++;
    return 1;
}

/* ── /proc itself ───────────────────────────────────────────────────── */

static int process_exists(int32_t pid) {
    process_lock_acquire();
    int exists = linux_process_find_any(pid) != NULL;
    process_lock_release();
    return exists;
}

static int root_lookup(vnode_t *directory, const char *name, vnode_t **out) {
    int result = ramfs_directory_operations->lookup(directory, name, out);
    if (result == 0) return 0;
    if (text_equal(name, "self")) { *out = self_create(directory, NODE_SELF); return *out ? 0 : -ENOMEM; }
    if (text_equal(name, "thread-self")) { *out = self_create(directory, NODE_THREAD_SELF); return *out ? 0 : -ENOMEM; }
    int32_t pid;
    if (!parse_number(name, &pid) || !process_exists(pid)) return VFS_ERROR_NOT_FOUND;
    *out = process_directory_create(directory, pid, 0);
    return *out ? 0 : -ENOMEM;
}

static int root_readdir(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    if (*cursor < ROOT_DYNAMIC_BASE) {
        int result = ramfs_directory_operations->readdir(directory, cursor, entry);
        if (result != 0) return result;
        *cursor = ROOT_DYNAMIC_BASE;
    }
    if (*cursor == ROOT_SELF_CURSOR || *cursor == ROOT_THREAD_SELF_CURSOR) {
        entry_fill(entry, *cursor == ROOT_SELF_CURSOR ? "self" : "thread-self", VFS_TYPE_LNK, directory->inode_number + 1 + *cursor - ROOT_DYNAMIC_BASE);
        (*cursor)++;
        return 1;
    }
    int32_t after = *cursor > ROOT_PROCESS_BASE ? (int32_t)(*cursor - ROOT_PROCESS_BASE) : 0;
    process_lock_acquire();
    linux_process_t *process = linux_process_after(after);
    int32_t pid = process ? linux_pid(process) : 0;
    process_lock_release();
    if (!pid) return 0;
    number_entry_fill(entry, pid, VFS_TYPE_DIR, INODE_BASE + ((uint64_t)pid << INODE_PROCESS_SHIFT));
    *cursor = ROOT_PROCESS_BASE + (uint64_t)pid;
    return 1;
}

/* ── Directories below /proc/<pid> ──────────────────────────────────── */

static int descriptor_access(const process_view_t *view) {
    return process_may_access(view->process) ? 0 : -EACCES;
}

/* The process's file at descriptor with a reference: another thread may close it, and the process may exit. */
static open_file_t *descriptor_file(const process_view_t *view, int32_t descriptor) {
    fd_table_t *table = fd_table_reference_of(view->process);
    open_file_t *file = fd_get_reference(table, descriptor);
    if (table) fd_table_release(table);
    return file;
}

static int descriptor_open(const process_view_t *view, int32_t descriptor) {
    open_file_t *file = descriptor_file(view, descriptor);
    if (file) open_file_release(file);
    return file != NULL;
}

static int descriptors_lookup(vnode_t *directory, const process_node_t *node, const char *name, vnode_t **out) {
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    int32_t descriptor;
    if ((result = descriptor_access(&view)) == 0 && (!parse_number(name, &descriptor) || !descriptor_open(&view, descriptor)))
        result = VFS_ERROR_NOT_FOUND;
    view_release(&view);
    if (result < 0) return result;
    node_kind_t kind = node->entry->directory == DIRECTORY_DESCRIPTORS ? NODE_DESCRIPTOR_LINK : NODE_DESCRIPTOR_INFORMATION;
    *out = descriptor_node_create(directory, node, kind, descriptor);
    return *out ? 0 : -ENOMEM;
}

static int threads_lookup(vnode_t *directory, const process_node_t *node, const char *name, vnode_t **out) {
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    int32_t tid;
    int found = parse_number(name, &tid) && thread_present(&view, tid);
    view_release(&view);
    if (!found) return VFS_ERROR_NOT_FOUND;
    *out = process_directory_create(directory, node->pid, tid);
    return *out ? 0 : -ENOMEM;
}

static int namespaces_lookup(vnode_t *directory, const process_node_t *node, const char *name, vnode_t **out) {
    process_view_t view;
    int result = view_resolve(node, &view);
    int kind = namespace_kind_find(name);
    if (result < 0) return result;
    int zombie = view.process->zombie;
    view_release(&view);
    if (kind < 0 || zombie) return VFS_ERROR_NOT_FOUND;
    *out = namespace_node_create(directory, node, kind);
    return *out ? 0 : -ENOMEM;
}

static int process_directory_lookup(vnode_t *directory, const char *name, vnode_t **out) {
    const process_node_t *node = directory->private;
    if (node->kind == NODE_ENTRY) {
        if (node->entry->directory == DIRECTORY_THREADS) return threads_lookup(directory, node, name, out);
        if (node->entry->directory == DIRECTORY_NAMESPACES) return namespaces_lookup(directory, node, name, out);
        return descriptors_lookup(directory, node, name, out);
    }
    uint64_t index;
    const process_entry_t *entry = entry_named(node, name, &index);
    if (!entry) return VFS_ERROR_NOT_FOUND;
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    view_release(&view);
    *out = entry_create(directory, node, entry, index);
    return *out ? 0 : -ENOMEM;
}

static int process_entries_readdir(vnode_t *directory, const process_node_t *node, uint64_t *cursor, vfs_directory_entry_t *entry) {
    for (uint64_t position = *cursor - FIRST_ENTRY_CURSOR; position < ENTRY_COUNT; position++) {
        if (!entry_present(&entries[position], node)) continue;
        entry_fill(entry, entries[position].name, entries[position].type, directory->inode_number + position + 1);
        *cursor = FIRST_ENTRY_CURSOR + position + 1;
        return 1;
    }
    return 0;
}

static int descriptors_readdir(vnode_t *directory, const process_node_t *node, uint64_t *cursor, vfs_directory_entry_t *entry) {
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    if ((result = descriptor_access(&view)) < 0) { view_release(&view); return result; }
    fd_table_t *table = fd_table_reference_of(view.process);
    view_release(&view);
    int descriptor = table ? fd_next_open(table, (int)(*cursor - FIRST_ENTRY_CURSOR)) : -1;
    if (table) fd_table_release(table);
    if (descriptor < 0) return 0;
    number_entry_fill(entry, descriptor, node->entry->directory == DIRECTORY_DESCRIPTORS ? VFS_TYPE_LNK : VFS_TYPE_REG,
                      directory->inode_number + (uint64_t)descriptor + 1);
    *cursor = FIRST_ENTRY_CURSOR + (uint64_t)descriptor + 1;
    return 1;
}

/* The live thread with the smallest TID above the last one listed; linear in the thread count, which stays in the tens. */
static int threads_readdir(vnode_t *directory, const process_node_t *node, uint64_t *cursor, vfs_directory_entry_t *entry) {
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    uint64_t after = *cursor - FIRST_ENTRY_CURSOR, best = 0;
    process_lock_acquire();
    for (thread_t *thread = view.process->process->threads; thread; thread = thread->process_next)
        if (thread->state != THREAD_DEAD && thread->linux_thread && thread->tid > after && (!best || thread->tid < best)) best = thread->tid;
    process_lock_release();
    view_release(&view);
    if (!best) return 0;
    number_entry_fill(entry, (int64_t)best, VFS_TYPE_DIR, directory->inode_number + best);
    *cursor = FIRST_ENTRY_CURSOR + best;
    return 1;
}

static int namespaces_readdir(vnode_t *directory, const process_node_t *node, uint64_t *cursor, vfs_directory_entry_t *entry) {
    process_view_t view;
    int result = view_resolve(node, &view);
    uint64_t kind = *cursor - FIRST_ENTRY_CURSOR;
    if (result < 0) return result;
    int zombie = view.process->zombie;
    view_release(&view);
    if (kind >= NAMESPACE_KIND_COUNT || zombie) return 0;
    entry_fill(entry, namespace_kind_name((int)kind), VFS_TYPE_LNK, directory->inode_number + kind + 1);
    (*cursor)++;
    return 1;
}

static int process_directory_readdir(vnode_t *directory, uint64_t *cursor, vfs_directory_entry_t *entry) {
    if (dot_entries(directory, cursor, entry)) return 1;
    const process_node_t *node = directory->private;
    if (node->kind == NODE_PROCESS) return process_entries_readdir(directory, node, cursor, entry);
    if (node->entry->directory == DIRECTORY_THREADS) return threads_readdir(directory, node, cursor, entry);
    if (node->entry->directory == DIRECTORY_NAMESPACES) return namespaces_readdir(directory, node, cursor, entry);
    return descriptors_readdir(directory, node, cursor, entry);
}

/* ── Files ──────────────────────────────────────────────────────────── */

static int file_open(vnode_t *vnode, open_file_t *file) {
    const process_node_t *node = vnode->private;
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    if (node->kind == NODE_ENTRY) {
        uint32_t access = file->status_flags & O_ACCMODE;
        if (access != O_RDONLY && !node->entry->write) result = -EACCES;
        else if (node->entry->flags & ENTRY_ACCESS_CHECKED && !process_may_access(view.process)) result = -EACCES;
    } else if (!process_may_access(view.process)) {
        result = -EACCES;
    }
    view_release(&view);
    return result;
}

static int64_t text_copy(const text_t *text, void *buffer, const uint64_t window[2]) {
    uint64_t offset = window[0], length = window[1];
    if (offset >= text->length) return 0;
    if (length > text->length - offset) length = text->length - offset;
    memory_copy(buffer, text->buffer + offset, length);
    return (int64_t)length;
}

static int64_t shown_read(const process_node_t *node, process_view_t *view, void *buffer, const uint64_t window[2]) {
    char *content = kmalloc(TEXT_CAPACITY);
    if (!content) return -ENOMEM;
    text_t text = { content, 0, TEXT_CAPACITY, 0 };
    content[0] = '\0';
    if (node->kind == NODE_DESCRIPTOR_INFORMATION) {
        open_file_t *file = descriptor_file(view, node->descriptor);
        if (file) descriptor_information(file, &text);
        if (file) open_file_release(file);
    } else {
        view_lock(node, view);
        node->entry->show(view, &text);
        view_unlock(view);
    }
    int64_t result = text_copy(&text, buffer, window);
    kfree(content);
    return result;
}

static int64_t file_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    const process_node_t *node = vnode->private;
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    const uint64_t window[2] = { offset, length };
    int64_t produced = node->kind == NODE_ENTRY && node->entry->read ? node->entry->read(&view, buffer, offset, length)
                                                                 : shown_read(node, &view, buffer, window);
    view_release(&view);
    return produced;
}

static int64_t file_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)offset;
    const process_node_t *node = vnode->private;
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    int64_t written = -EACCES;
    if (node->kind == NODE_ENTRY && node->entry->write) {
        view_lock(node, &view);
        written = node->entry->write(&view, buffer, length);
        view_unlock(&view);
    }
    view_release(&view);
    return written;
}

/* Shells open writable files with O_TRUNC; they have no stored contents to cut. */
static int file_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }

/* ── Links ──────────────────────────────────────────────────────────── */

static int64_t self_link(node_kind_t kind, char *buffer, uint64_t size) {
    linux_thread_t *thread = linux_current_thread();
    if (!thread) return -ENOENT;
    char text[48];
    text_t line = TEXT_INITIALIZER(text);
    text_append_decimal(&line, (uint64_t)linux_pid(thread->process));
    if (kind == NODE_THREAD_SELF) {
        text_append(&line, "/task/");
        text_append_decimal(&line, thread->thread->tid);
    }
    return text_link(text, buffer, size);
}

static int64_t view_link(const process_node_t *node, const process_view_t *view, char *buffer, uint64_t size) {
    if (!process_may_access(view->process)) return -EACCES;
    if (node->kind == NODE_NAMESPACE_LINK) return namespace_link(view->process, node->descriptor, buffer, size);
    if (node->kind == NODE_ENTRY) return node->entry->link(view, buffer, size);
    open_file_t *file = descriptor_file(view, node->descriptor);
    if (!file) return -ENOENT;
    int64_t length = descriptor_link(file, buffer, size);
    open_file_release(file);
    return length;
}

static int64_t link_read(vnode_t *vnode, char *buffer, uint64_t size) {
    const process_node_t *node = vnode->private;
    if (node->kind == NODE_SELF || node->kind == NODE_THREAD_SELF) return self_link(node->kind, buffer, size);
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    int64_t length = view_link(node, &view, buffer, size);
    view_release(&view);
    return length;
}

static int namespace_link_follow(vnode_t *vnode, dentry_t **target) {
    const process_node_t *node = vnode->private;
    process_view_t view;
    int result = view_resolve(node, &view);
    if (result < 0) return result;
    result = process_may_access(view.process) ? namespace_follow(view.process, node->descriptor, target) : -EACCES;
    view_release(&view);
    return result;
}

/* ── Setup ──────────────────────────────────────────────────────────── */

void process_filesystem_initialize(vnode_t *proc_directory) {
    ramfs_directory_operations = proc_directory->ops;
    root_operations = *ramfs_directory_operations;
    root_operations.lookup = root_lookup;
    root_operations.readdir = root_readdir;
    proc_directory->ops = &root_operations;
    proc_directory->flags |= VNODE_FLAG_UNCACHED_NAMES;
    process_directory_operations = (vnode_ops_t){ .release = node_release, .lookup = process_directory_lookup,
                                                  .readdir = process_directory_readdir, .locks_itself = 1 };
    file_operations = (vnode_ops_t){ .release = node_release, .open = file_open, .read = file_read, .write = file_write,
                                     .truncate = file_truncate, .locks_itself = 1 };
    link_operations = (vnode_ops_t){ .release = node_release, .readlink = link_read, .locks_itself = 1 };
    namespace_link_operations = (vnode_ops_t){ .release = node_release, .readlink = link_read, .follow = namespace_link_follow,
                                               .locks_itself = 1 };
}
