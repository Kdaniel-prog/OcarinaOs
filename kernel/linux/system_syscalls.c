#include "task.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/lib/random.h"
#include "../../kernel/core/system_power.h"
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
#define RANDOM_CHUNK_BYTES 256
#define MAXIMUM_TRANSFER_BYTES 0x7FFFF000ULL   /* Linux MAX_RW_COUNT */
/* include/uapi/linux/reboot.h */
#define LINUX_REBOOT_MAGIC1         0xfee1deadu
#define LINUX_REBOOT_MAGIC2         672274793u
#define LINUX_REBOOT_MAGIC2A        85072278u
#define LINUX_REBOOT_MAGIC2B        369367448u
#define LINUX_REBOOT_MAGIC2C        537993216u
#define LINUX_REBOOT_CMD_RESTART    0x01234567u
#define LINUX_REBOOT_CMD_HALT       0xCDEF0123u
#define LINUX_REBOOT_CMD_CAD_ON     0x89ABCDEFu
#define LINUX_REBOOT_CMD_CAD_OFF    0x00000000u
#define LINUX_REBOOT_CMD_POWER_OFF  0x4321FEDCu
#define LINUX_REBOOT_CMD_RESTART2   0xA1B2C3D4u
#define LINUX_REBOOT_CMD_SW_SUSPEND 0xD000FCE2u
#define REBOOT_COMMAND_LENGTH       256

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

static int reboot_magic_valid(uint32_t magic1, uint32_t magic2) {
    return magic1 == LINUX_REBOOT_MAGIC1 && (magic2 == LINUX_REBOOT_MAGIC2 || magic2 == LINUX_REBOOT_MAGIC2A ||
                                             magic2 == LINUX_REBOOT_MAGIC2B || magic2 == LINUX_REBOOT_MAGIC2C);
}

/* Linux kernel/reboot.c order: CAP_SYS_BOOT (EPERM), magic (EINVAL), command; nothing kills processes or syncs first. */
static int64_t sys_reboot(uint64_t magic1, uint64_t magic2, uint64_t command, uint64_t argument) {
    if (linux_current_process()->uid != 0) return -EPERM;
    if (!reboot_magic_valid((uint32_t)magic1, (uint32_t)magic2)) return -EINVAL;
    char restart_command[REBOOT_COMMAND_LENGTH];
    switch ((uint32_t)command) {
    case LINUX_REBOOT_CMD_RESTART:   system_power_down(SYSTEM_POWER_RESTART);
    case LINUX_REBOOT_CMD_HALT:      system_power_down(SYSTEM_POWER_HALT);
    case LINUX_REBOOT_CMD_POWER_OFF: system_power_down(SYSTEM_POWER_OFF);
    case LINUX_REBOOT_CMD_RESTART2:
        // The command string goes to the firmware on some architectures; x86 only checks that it is readable.
        if (copy_string_from_user(restart_command, argument, sizeof(restart_command) - 1) < 0) return -EFAULT;
        system_power_down(SYSTEM_POWER_RESTART);
    case LINUX_REBOOT_CMD_CAD_ON:
    case LINUX_REBOOT_CMD_CAD_OFF:   return 0;   // no Ctrl-Alt-Del handling exists to switch
    case LINUX_REBOOT_CMD_SW_SUSPEND: return -ENOSYS;   // a kernel without CONFIG_HIBERNATION (GAP-3)
    default:                         return -EINVAL;
    }
}

void linux_register_system_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 63,  sys_uname);
    SYSCALL(table, 97,  sys_getrlimit);
    SYSCALL(table, 99,  sys_sysinfo);
    SYSCALL(table, 160, sys_setrlimit);
    SYSCALL(table, 169, sys_reboot);
    SYSCALL(table, 302, sys_prlimit64);
    SYSCALL(table, 318, sys_getrandom);
    SYSCALL(table, 400, sys_shm_create);
}
