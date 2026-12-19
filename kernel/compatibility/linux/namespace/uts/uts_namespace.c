/* UTS namespaces: the host and domain name uname, sethostname and setdomainname use; see docs/kernel/linux-abi.md ("Namespaces"). */
#include "compatibility/linux/namespace/namespace.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include <stddef.h>

#define UTS_NAME_CAPACITY 65
#define UTS_INITIAL_INODE 0xEFFFFFFEULL

static const char *const system_name = "Linux";
static const char *const release     = "6.1.0-ocarina";
static const char *const version     = "#1 SMP OcarinaOs";
static const char *const machine     = "x86_64";

typedef struct uts_namespace {
    namespace_t base;
    char        node_name[UTS_NAME_CAPACITY];
    char        domain_name[UTS_NAME_CAPACITY];
} uts_namespace_t;

static namespace_t *uts_create(const linux_process_t *process);

static void uts_destroy(namespace_t *namespace) { kfree(namespace); }

const namespace_operations_t uts_namespace_operations = {
    .name = "uts", .kind = NAMESPACE_UTS, .clone_flag = CLONE_NEWUTS, .initial_inode = UTS_INITIAL_INODE,
    .create = uts_create, .destroy = uts_destroy,
};

/* The pointer and the names it holds are read and written under the process lock. */
static uts_namespace_t *uts_of(const linux_process_t *process) { return (uts_namespace_t *)process->namespaces[NAMESPACE_UTS]; }

static namespace_t *uts_create(const linux_process_t *process) {
    uts_namespace_t *created = (uts_namespace_t *)namespace_allocate(sizeof(uts_namespace_t), &uts_namespace_operations);
    if (!created) return NULL;
    process_lock_acquire();
    const uts_namespace_t *source = process ? uts_of(process) : NULL;
    string_copy(created->node_name, source ? source->node_name : "ocarina", UTS_NAME_CAPACITY);
    string_copy(created->domain_name, source ? source->domain_name : "(none)", UTS_NAME_CAPACITY);
    process_lock_release();
    return &created->base;
}

static int64_t sys_uname(uint64_t address) {
    struct utsname names;
    memory_set(&names, 0, sizeof(names));
    string_copy(names.sysname,  system_name,     sizeof(names.sysname));
    string_copy(names.release,  release,         sizeof(names.release));
    string_copy(names.version,  version,         sizeof(names.version));
    string_copy(names.machine,  machine,         sizeof(names.machine));
    process_lock_acquire();
    const uts_namespace_t *uts = uts_of(linux_current_process());
    string_copy(names.nodename, uts->node_name,   sizeof(names.nodename));
    string_copy(names.domainname, uts->domain_name, sizeof(names.domainname));
    process_lock_release();
    return copy_to_user(address, &names, sizeof(names));
}

/* Linux sethostname and setdomainname: CAP_SYS_ADMIN, at most 64 bytes, no NUL needed; field is the name's offset. */
static int64_t name_set(size_t field, uint64_t address, int64_t length) {
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (length < 0 || length >= UTS_NAME_CAPACITY) return -EINVAL;
    char name[UTS_NAME_CAPACITY] = { 0 };
    if (length && copy_from_user(name, address, (uint64_t)length) < 0) return -EFAULT;
    process_lock_acquire();
    memory_copy((char *)uts_of(linux_current_process()) + field, name, UTS_NAME_CAPACITY);
    process_lock_release();
    return 0;
}

static int64_t sys_sethostname(uint64_t address, int64_t length) {
    return name_set(offsetof(uts_namespace_t, node_name), address, length);
}

static int64_t sys_setdomainname(uint64_t address, int64_t length) {
    return name_set(offsetof(uts_namespace_t, domain_name), address, length);
}

void uts_namespace_register_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 63,  sys_uname);
    SYSCALL(table, 170, sys_sethostname);
    SYSCALL(table, 171, sys_setdomainname);
}
