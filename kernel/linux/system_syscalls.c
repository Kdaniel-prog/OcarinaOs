#include "task.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/lib/random.h"
#include "platform/firmware.h"
#include "platform/acpi.h"
#include "platform/serial.h"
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
#define LINUX_REBOOT_MAGIC1        0xFEE1DEADU
#define LINUX_REBOOT_MAGIC2        672274793U
#define LINUX_REBOOT_MAGIC2A       85072278U
#define LINUX_REBOOT_MAGIC2B       369367448U
#define LINUX_REBOOT_MAGIC2C       537993216U
#define LINUX_REBOOT_CMD_RESTART   0x01234567U
#define LINUX_REBOOT_CMD_HALT      0xCDEF0123U
#define LINUX_REBOOT_CMD_CAD_ON    0x89ABCDEFU
#define LINUX_REBOOT_CMD_CAD_OFF   0x00000000U
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321FEDCU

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

/* Linux check_prlimit_permission: all six real, effective and saved IDs match the caller's real ones, or CAP_SYS_RESOURCE. */
static int prlimit_permitted(linux_process_t *target) {
    const credentials_t *caller = current_credentials(), *owner = linux_process_credentials(target);
    if (target == linux_current_process() || !owner) return 1;
    int same_ids = caller->uid == owner->uid && caller->uid == owner->euid && caller->uid == owner->suid &&
                   caller->gid == owner->gid && caller->gid == owner->egid && caller->gid == owner->sgid;
    return same_ids || credentials_capable(caller, CAP_SYS_RESOURCE);
}

/* Linux order: copy the new limit (EFAULT), find the process (ESRCH), permission (EPERM), check it (EINVAL), store the old one. New limits are not enforced yet (PROC-3). */
static int64_t sys_prlimit64(int32_t pid, uint64_t resource, uint64_t new_limit, uint64_t old_limit) {
    struct rlimit requested;
    if (new_limit && copy_from_user(&requested, new_limit, sizeof(requested)) < 0) return -EFAULT;
    linux_process_t *target = pid ? linux_process_find(pid) : linux_current_process();
    if (!target) return -ESRCH;
    if (!prlimit_permitted(target)) return -EPERM;
    if (resource >= RLIMIT_COUNT) return -EINVAL;
    if (new_limit && requested.rlim_cur > requested.rlim_max) return -EINVAL;
    if (!old_limit) return 0;
    struct rlimit previous;
    resource_limit(resource, &previous);
    return copy_to_user(old_limit, &previous, sizeof(previous));
}

static int64_t sys_getrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, 0, limit); }
static int64_t sys_setrlimit(uint64_t resource, uint64_t limit) { return sys_prlimit64(0, resource, limit, 0); }

static int reboot_magic_valid(uint32_t magic, uint32_t second_magic) {
    return magic == LINUX_REBOOT_MAGIC1 &&
           (second_magic == LINUX_REBOOT_MAGIC2 || second_magic == LINUX_REBOOT_MAGIC2A ||
            second_magic == LINUX_REBOOT_MAGIC2B || second_magic == LINUX_REBOOT_MAGIC2C);
}

/* Linux reboot(2): userspace syncs first (init does); Ctrl+Alt+Del is not routed anywhere, so CAD_ON/OFF only succeed. */
static int64_t sys_reboot(uint64_t magic, uint64_t second_magic, uint64_t command) {
    if (!capable(CAP_SYS_BOOT)) return -EPERM;
    if (!reboot_magic_valid((uint32_t)magic, (uint32_t)second_magic)) return -EINVAL;
    switch ((uint32_t)command) {
    case LINUX_REBOOT_CMD_CAD_ON:
    case LINUX_REBOOT_CMD_CAD_OFF:
        return 0;
    case LINUX_REBOOT_CMD_RESTART:
        serial_puts("reboot: Restarting system\n");
        acpi_reset();
        return 0;
    case LINUX_REBOOT_CMD_POWER_OFF:
        serial_puts("reboot: Power down\n");
        firmware_shutdown();
        return 0;
    case LINUX_REBOOT_CMD_HALT:
        serial_puts("reboot: System halted\n");
        for (;;) __asm__ volatile ("cli; hlt");
    default:
        return -EINVAL;
    }
}

#define SHM_OBJECT_MODE 0600   /* like a memfd: other users get the buffer only by descriptor passing */

/* OcarinaOs extension 400: shm_create(name, size) creates /dev/shm/<name> and returns an open descriptor. */
static int64_t sys_shm_create(uint64_t name_address, uint64_t size) {
    if (!size) return -EINVAL;
    char name[SHM_NAME_MAX];
    name[SHM_NAME_MAX - 1] = '\0';   /* longer names are cut, as before */
    int64_t copied = copy_string_from_user(name, name_address, SHM_NAME_MAX - 1);
    if (copied < 0) return copied;
    vnode_t *vn = devfs_shm_create(name, size);
    if (!vn) return -ENOMEM;
    vn->uid = current_credentials()->fsuid;
    ramfs_set_access(vn, SHM_OBJECT_MODE, current_credentials()->fsgid);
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
    SYSCALL(table, 169, sys_reboot);
    SYSCALL(table, 302, sys_prlimit64);
    SYSCALL(table, 318, sys_getrandom);
    SYSCALL(table, 400, sys_shm_create);
}
