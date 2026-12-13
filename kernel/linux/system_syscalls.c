#include "task.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/vfs/devfs.h"
#include <stddef.h>

extern volatile uint64_t tick_count;

#define TICKS_PER_SECOND  100
#define PAGE_BYTES        4096
#define DEFAULT_STACK_LIMIT (8ULL * 1024 * 1024)
#define RLIMIT_COUNT      16
#define GRND_NONBLOCK     1
#define GRND_RANDOM       2
#define GRND_INSECURE     4
#define SHM_NAME_MAX      64
#define RANDOM_BLOCK_WORDS 8
#define MAXIMUM_TRANSFER_BYTES 0x7FFFF000ULL   /* Linux MAX_RW_COUNT */

static const char *const system_name = "Linux";
static const char *const node_name   = "ocarina";
static const char *const release     = "6.1.0-ocarina";
static const char *const version     = "#1 SMP OcarinaOs";
static const char *const machine     = "x86_64";

static int64_t sys_uname(uint64_t address) {
    struct utsname names;
    memory_set(&names, 0, sizeof(names));
    string_copy(names.sysname,  system_name, sizeof(names.sysname));
    string_copy(names.nodename, node_name,   sizeof(names.nodename));
    string_copy(names.release,  release,     sizeof(names.release));
    string_copy(names.version,  version,     sizeof(names.version));
    string_copy(names.machine,  machine,     sizeof(names.machine));
    string_copy(names.domainname, "(none)",  sizeof(names.domainname));
    return copy_to_user(address, &names, sizeof(names));
}

static int64_t sys_sysinfo(uint64_t address) {
    struct sysinfo information;
    memory_set(&information, 0, sizeof(information));
    uint16_t processes = 0;
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table) processes++;
    information.uptime   = (int64_t)(tick_count / TICKS_PER_SECOND);
    information.freeram  = (uint64_t)pmm_free_pages() * PAGE_BYTES;
    information.totalram = (uint64_t)pmm_total_pages() * PAGE_BYTES;
    information.procs    = processes;
    information.mem_unit = 1;
    return copy_to_user(address, &information, sizeof(information));
}

/* Not cryptographic: xorshift seeded from the time-stamp counter (no hardware RNG driver yet). */
static uint64_t random_state;

static uint64_t next_random(void) {
    if (!random_state) {
        uint32_t low, high;
        __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
        random_state = ((uint64_t)high << 32 | low) | 1;
    }
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

/* Like Linux get_random_bytes_user: a fault after some bytes returns the count copied so far. */
static int64_t sys_getrandom(uint64_t buffer, uint64_t length, uint64_t flags) {
    if (flags & ~(uint64_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -EINVAL;
    if ((flags & (GRND_INSECURE | GRND_RANDOM)) == (GRND_INSECURE | GRND_RANDOM)) return -EINVAL;
    if (length > MAXIMUM_TRANSFER_BYTES) length = MAXIMUM_TRANSFER_BYTES;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    uint64_t copied = 0;
    while (copied < length) {
        uint64_t block[RANDOM_BLOCK_WORDS];
        for (int index = 0; index < RANDOM_BLOCK_WORDS; index++) block[index] = next_random();
        uint64_t chunk = length - copied < sizeof(block) ? length - copied : sizeof(block);
        if (copy_to_user(buffer + copied, block, chunk) < 0) return copied ? (int64_t)copied : -EFAULT;
        copied += chunk;
    }
    return (int64_t)copied;
}

static void resource_limit(uint64_t resource, struct rlimit *limit) {
    limit->rlim_cur = limit->rlim_max = RLIM_INFINITY;
    if (resource == RLIMIT_NOFILE) limit->rlim_cur = limit->rlim_max = FD_MAX;
    if (resource == RLIMIT_STACK) limit->rlim_cur = DEFAULT_STACK_LIMIT;
}

/* Linux order: copy the new limit (EFAULT), find the process (ESRCH), check it (EINVAL), store the old one. New limits are not enforced yet (PROC-3). */
static int64_t sys_prlimit64(int64_t pid, uint64_t resource, uint64_t new_limit, uint64_t old_limit) {
    struct rlimit requested;
    if (new_limit && copy_from_user(&requested, new_limit, sizeof(requested)) < 0) return -EFAULT;
    if (pid && !linux_process_find((int32_t)pid)) return -ESRCH;
    if (resource >= RLIMIT_COUNT) return -EINVAL;
    if (new_limit && requested.rlim_cur > requested.rlim_max) return -EINVAL;
    if (!old_limit) return 0;
    struct rlimit previous;
    resource_limit(resource, &previous);
    return copy_to_user(old_limit, &previous, sizeof(previous));
}

static int64_t sys_getrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, 0, limit); }
static int64_t sys_setrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, limit, 0); }

/* OcarinaOs extension 400: shm_create(name, size) creates /dev/shm/<name> and returns an open descriptor. */
static int64_t sys_shm_create(uint64_t name_address, uint64_t size) {
    if (!size) return -EINVAL;
    char name[SHM_NAME_MAX];
    name[SHM_NAME_MAX - 1] = '\0';   /* longer names are cut, as before */
    int64_t copied = copy_string_from_user(name, name_address, SHM_NAME_MAX - 1);
    if (copied < 0) return copied;
    vnode_t *vn = devfs_shm_create(name, size);
    if (!vn) return -ENOMEM;
    char path[sizeof("/dev/shm/") + SHM_NAME_MAX];
    string_copy(path, "/dev/shm/", sizeof(path));
    string_copy(path + sizeof("/dev/shm/") - 1, name, SHM_NAME_MAX);
    open_file_t *file;
    int result = open_file_from_vnode(vn, path, O_RDWR, &file);
    if (result < 0) return result;
    return fd_install(linux_current_process()->files, file, 0, 0);
}

void linux_register_system_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 63,  sys_uname);
    SYSCALL(table, 97,  sys_getrlimit);
    SYSCALL(table, 99,  sys_sysinfo);
    SYSCALL(table, 160, sys_setrlimit);
    SYSCALL(table, 302, sys_prlimit64);
    SYSCALL(table, 318, sys_getrandom);
    SYSCALL(table, 400, sys_shm_create);
}
