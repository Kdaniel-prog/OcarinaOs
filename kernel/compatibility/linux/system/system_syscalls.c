#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "sched/kernel_lock.h"
#include "mm/physical/pmm.h"
#include "vfs/pseudo_filesystems/devfs/devfs.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "lib/crypto/random.h"
#include <stddef.h>

extern volatile uint64_t tick_count;

#define TICKS_PER_SECOND  100
#define PAGE_BYTES        4096
#define DEFAULT_STACK_LIMIT (8ULL * 1024 * 1024)
#define DEFAULT_QUEUE_LIMIT 32768   /* threads per user and queued signals per user; Linux scales it with RAM, docs/kernel/linux-abi.md */
#define DEFAULT_LOCKED_MEMORY_LIMIT (8ULL * 1024 * 1024)   /* Linux MLOCK_LIMIT since 5.16 */
#define DEFAULT_OPEN_FILES_SOFT 1024     /* Linux INR_OPEN_CUR: select()-safe */
#define DEFAULT_OPEN_FILES_HARD 524288   /* systemd's default hard limit, what Proton's esync asks for */
#define GRND_NONBLOCK     1
#define GRND_RANDOM       2
#define GRND_INSECURE     4
#define SHM_NAME_MAX      64
#define RANDOM_CHUNK_BYTES 256
#define MAXIMUM_TRANSFER_BYTES 0x7FFFF000ULL   /* Linux MAX_RW_COUNT */

static int64_t sys_sysinfo(uint64_t address) {
    struct sysinfo information;
    memory_set(&information, 0, sizeof(information));
    uint16_t processes = 0;
    process_lock_acquire();
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table) processes++;
    process_lock_release();
    information.uptime   = (int64_t)(tick_count / TICKS_PER_SECOND);
    information.freeram  = (uint64_t)pmm_free_pages() * PAGE_BYTES;
    information.totalram = (uint64_t)pmm_total_pages() * PAGE_BYTES;
    information.procs    = processes;
    information.mem_unit = 1;
    return copy_to_user(address, &information, sizeof(information));
}

/* Linux getrandom: blocks until the generator is seeded unless GRND_NONBLOCK (EAGAIN) or GRND_INSECURE; a fault after some bytes returns the count so far. */
static int64_t sys_getrandom(uint64_t buffer, uint64_t length, uint64_t flags) {
    if (flags & ~(uint64_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -EINVAL;
    if ((flags & (GRND_INSECURE | GRND_RANDOM)) == (GRND_INSECURE | GRND_RANDOM)) return -EINVAL;
    while (!(flags & GRND_INSECURE) && !random_is_seeded()) {
        if (flags & GRND_NONBLOCK) return -EAGAIN;
        if (random_collect_timer_entropy(linux_sleep_until) == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
    if (length > MAXIMUM_TRANSFER_BYTES) length = MAXIMUM_TRANSFER_BYTES;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    uint64_t copied = 0;
    while (copied < length) {
        uint8_t block[RANDOM_CHUNK_BYTES];
        uint64_t chunk = length - copied < sizeof(block) ? length - copied : sizeof(block);
        random_bytes(block, chunk);
        int fault = copy_to_user(buffer + copied, block, chunk);
        memory_set(block, 0, sizeof(block));
        if (fault < 0) return copied ? (int64_t)copied : -EFAULT;
        copied += chunk;
    }
    return (int64_t)copied;
}

void linux_resource_limits_default(struct rlimit *limits) {
    for (int resource = 0; resource < RLIM_NLIMITS; resource++)
        limits[resource] = (struct rlimit){ RLIM_INFINITY, RLIM_INFINITY };
    limits[RLIMIT_NOFILE] = (struct rlimit){ DEFAULT_OPEN_FILES_SOFT, DEFAULT_OPEN_FILES_HARD };
    limits[RLIMIT_STACK].rlim_cur = DEFAULT_STACK_LIMIT;
    limits[RLIMIT_MEMLOCK] = (struct rlimit){ DEFAULT_LOCKED_MEMORY_LIMIT, DEFAULT_LOCKED_MEMORY_LIMIT };
    limits[RLIMIT_NPROC] = (struct rlimit){ DEFAULT_QUEUE_LIMIT, DEFAULT_QUEUE_LIMIT };
    limits[RLIMIT_SIGPENDING] = (struct rlimit){ DEFAULT_QUEUE_LIMIT, DEFAULT_QUEUE_LIMIT };
    limits[RLIMIT_NICE] = (struct rlimit){ 0, 0 };
    limits[RLIMIT_RTPRIO] = (struct rlimit){ 0, 0 };
}

/* Linux do_prlimit checks: soft <= hard, NOFILE hard <= nr_open, a higher hard limit needs CAP_SYS_RESOURCE. */
static int64_t resource_limit_check(const linux_process_t *process, uint64_t resource, const struct rlimit *requested) {
    if (requested->rlim_cur > requested->rlim_max) return -EINVAL;
    if (resource == RLIMIT_NOFILE && requested->rlim_max > FD_TABLE_OPEN_MAXIMUM) return -EPERM;
    if (requested->rlim_max > process->resource_limits[resource].rlim_max && !credentials_capable(current_credentials(), CAP_SYS_RESOURCE)) return -EPERM;
    return 0;
}

/* Linux check_prlimit_permission: all six real, effective and saved IDs match the caller's real ones, or CAP_SYS_RESOURCE. */
static int prlimit_permitted(linux_process_t *target) {
    const credentials_t *caller = current_credentials(), *owner = linux_process_credentials(target);
    if (target == linux_current_process() || !owner) return 1;
    int same_ids = caller->uid == owner->uid && caller->uid == owner->euid && caller->uid == owner->suid &&
                   caller->gid == owner->gid && caller->gid == owner->egid && caller->gid == owner->sgid;
    return same_ids || credentials_capable(caller, CAP_SYS_RESOURCE);
}

typedef struct limit_change {
    uint64_t       resource;
    struct rlimit  requested, previous;
    int            store;        /* a new limit was given */
} limit_change_t;

/* Under the process lock, which guards the limits and keeps the found process valid; the errors come in Linux order. */
static int64_t limit_exchange(linux_process_t *process, limit_change_t *change) {
    if (!process) return -ESRCH;
    if (!prlimit_permitted(process)) return -EPERM;
    if (change->resource >= RLIM_NLIMITS) return -EINVAL;
    change->previous = process->resource_limits[change->resource];
    if (!change->store) return 0;
    int64_t result = resource_limit_check(process, change->resource, &change->requested);
    if (result == 0) process->resource_limits[change->resource] = change->requested;
    return result;
}

/* Another process's address space may be replaced by its execve, which runs under the kernel lock. */
static void memory_limits_apply(linux_process_t *process) {
    int other = process != linux_current_process();
    if (other) kernel_lock_acquire();
    linux_process_apply_memory_limits(process);
    if (other) kernel_lock_release();
}

/* Linux order: copy the new limit (EFAULT), find the process (ESRCH), permission (EPERM), check it (EINVAL), store the old one. */
static int64_t sys_prlimit64(int64_t pid, uint64_t resource, uint64_t new_limit, uint64_t old_limit) {
    limit_change_t change = { .resource = resource, .store = new_limit != 0 };
    if (new_limit && copy_from_user(&change.requested, new_limit, sizeof(change.requested)) < 0) return -EFAULT;
    process_lock_acquire();
    linux_process_t *process = pid ? linux_process_find((int32_t)pid) : linux_current_process();
    int64_t result = limit_exchange(process, &change);
    if (result == 0 && change.store) linux_process_hold(process);
    process_lock_release();
    if (result < 0) return result;
    if (change.store) {
        memory_limits_apply(process);
        linux_process_put(process);
    }
    return old_limit ? copy_to_user(old_limit, &change.previous, sizeof(change.previous)) : 0;
}

static int64_t sys_getrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, 0, limit); }
static int64_t sys_setrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, limit, 0); }

#define SHM_OBJECT_MODE 0600   /* like a memfd: other users get the buffer only by descriptor passing */

/* OcarinaOs extension 400: shm_create(name, size) creates /dev/shm/<name> and returns an open descriptor. */
static int64_t sys_shm_create(uint64_t name_address, uint64_t size) {
    if (!size) return -EINVAL;
    char name[SHM_NAME_MAX];
    name[SHM_NAME_MAX - 1] = '\0';   /* longer names are cut, as before */
    int64_t copied = copy_string_from_user(name, name_address, SHM_NAME_MAX - 1);
    if (copied < 0) return copied;
    vnode_t *vnode = devfs_shm_create(name, size);
    if (!vnode) return -ENOMEM;
    vnode->uid = current_credentials()->fsuid;
    ramfs_set_access(vnode, SHM_OBJECT_MODE, current_credentials()->fsgid);
    char path[sizeof("/dev/shm/") + SHM_NAME_MAX];
    string_copy(path, "/dev/shm/", sizeof(path));
    string_copy(path + sizeof("/dev/shm/") - 1, name, SHM_NAME_MAX);
    open_file_t *file;
    int result = open_file_from_vnode(vnode, path, O_RDWR, &file);
    if (result < 0) return result;
    return fd_install_current(file, 0);
}

void linux_register_system_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 97,  sys_getrlimit);
    SYSCALL(table, 99,  sys_sysinfo);
    SYSCALL(table, 160, sys_setrlimit);
    SYSCALL(table, 302, sys_prlimit64);
    SYSCALL(table, 318, sys_getrandom);
    SYSCALL(table, 400, sys_shm_create);
}
