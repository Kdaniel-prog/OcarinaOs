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

static const char *const system_name = "Linux";
static const char *const node_name   = "ocarina";
static const char *const release     = "6.1.0-ocarina";
static const char *const version     = "#1 SMP OcarinaOs";
static const char *const machine     = "x86_64";

static int64_t sys_uname(uint64_t address) {
    if (!user_range_valid(address, sizeof(struct utsname))) return -EFAULT;
    struct utsname *names = (struct utsname *)address;
    memory_set(names, 0, sizeof(*names));
    string_copy(names->sysname,  system_name, sizeof(names->sysname));
    string_copy(names->nodename, node_name,   sizeof(names->nodename));
    string_copy(names->release,  release,     sizeof(names->release));
    string_copy(names->version,  version,     sizeof(names->version));
    string_copy(names->machine,  machine,     sizeof(names->machine));
    string_copy(names->domainname, "(none)",  sizeof(names->domainname));
    return 0;
}

static int64_t sys_sysinfo(uint64_t address) {
    if (!user_range_valid(address, sizeof(struct sysinfo))) return -EFAULT;
    struct sysinfo *information = (struct sysinfo *)address;
    memory_set(information, 0, sizeof(*information));
    uint16_t processes = 0;
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table) processes++;
    information->uptime   = (int64_t)(tick_count / TICKS_PER_SECOND);
    information->freeram  = (uint64_t)pmm_free_pages() * PAGE_BYTES;
    information->totalram = (uint64_t)pmm_total_pages() * PAGE_BYTES;
    information->procs    = processes;
    information->mem_unit = 1;
    return 0;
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

static int64_t sys_getrandom(uint64_t buffer, uint64_t length, uint64_t flags) {
    if (flags & ~(uint64_t)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) return -EINVAL;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    uint8_t *bytes = (uint8_t *)buffer;
    for (uint64_t index = 0; index < length; index++) bytes[index] = (uint8_t)next_random();
    return (int64_t)length;
}

static void resource_limit(uint64_t resource, struct rlimit *limit) {
    limit->rlim_cur = limit->rlim_max = RLIM_INFINITY;
    if (resource == RLIMIT_NOFILE) limit->rlim_cur = limit->rlim_max = FD_MAX;
    if (resource == RLIMIT_STACK) limit->rlim_cur = DEFAULT_STACK_LIMIT;
}

static int64_t sys_prlimit64(int64_t pid, uint64_t resource, uint64_t new_limit, uint64_t old_limit) {
    (void)new_limit;
    if (resource >= RLIMIT_COUNT) return -EINVAL;
    if (pid && !linux_process_find((int32_t)pid)) return -ESRCH;
    if (old_limit) {
        if (!user_range_valid(old_limit, sizeof(struct rlimit))) return -EFAULT;
        resource_limit(resource, (struct rlimit *)old_limit);
    }
    return 0;
}

static int64_t sys_getrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, 0, limit); }
static int64_t sys_setrlimit(uint64_t resource) { return resource >= RLIMIT_COUNT ? -EINVAL : 0; }

/* OcarinaOs extension 400: shm_create(name, size) creates /dev/shm/<name> and returns an open descriptor. */
static int64_t sys_shm_create(uint64_t name_address, uint64_t size) {
    if (!user_string_valid(name_address) || !size) return -EINVAL;
    char name[SHM_NAME_MAX];
    string_copy(name, (const char *)name_address, sizeof(name));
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
