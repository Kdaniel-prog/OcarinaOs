/* IPC namespaces: the scope of SysV and POSIX message objects, which do not exist yet; see docs/kernel/linux-abi.md ("Namespaces"). */
#include "compatibility/linux/namespace/namespace.h"
#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"

#define IPC_INITIAL_INODE 0xEFFFFFFFULL

static namespace_t *ipc_create(const linux_process_t *process) {
    (void)process;
    return namespace_allocate(sizeof(namespace_t), &ipc_namespace_operations);
}

static void ipc_destroy(namespace_t *namespace) { kfree(namespace); }

const namespace_operations_t ipc_namespace_operations = {
    .name = "ipc", .kind = NAMESPACE_IPC, .clone_flag = CLONE_NEWIPC, .initial_inode = IPC_INITIAL_INODE,
    .create = ipc_create, .destroy = ipc_destroy,
};
