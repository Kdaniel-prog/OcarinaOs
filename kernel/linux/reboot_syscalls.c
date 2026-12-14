/* kernel/linux/reboot_syscalls.c — reboot(2) and kexec_load(2) with Linux's checks and errno values (see docs/crash-capture.md). */
#include "task.h"
#include "core/kexec.h"
#include "platform/acpi.h"
#include "platform/firmware.h"
#include "platform/serial.h"
#include "vfs/vfs.h"
#include "mm/user_memory.h"
#include <stddef.h>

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
#define LINUX_REBOOT_CMD_KEXEC      0x45584543u
#define RESTART2_ARGUMENT_BYTES     256

#define KEXEC_ON_CRASH              0x00000001u
#define KEXEC_UPDATE_ELFCOREHDR     0x00000004u
#define KEXEC_CRASH_HOTPLUG_SUPPORT 0x00000008u
#define KEXEC_FLAGS                 (KEXEC_ON_CRASH | KEXEC_UPDATE_ELFCOREHDR | KEXEC_CRASH_HOTPLUG_SUPPORT)
#define KEXEC_ARCH_MASK             0xffff0000u
#define KEXEC_ARCH_DEFAULT          (0u << 16)
#define KEXEC_ARCH_X86_64           (62u << 16)

static int caller_may_boot(void) { return linux_current_process()->uid == 0; }   /* CAP_SYS_BOOT */

static void __attribute__((noreturn)) machine_halt(void) {
    serial_puts("reboot: System halted\n");
    for (;;) __asm__ volatile("cli; hlt");
}

static int64_t sys_reboot(uint64_t magic1, uint64_t magic2, uint64_t command, uint64_t argument) {
    if (!caller_may_boot()) return -EPERM;
    uint32_t second_magic = (uint32_t)magic2;
    if ((uint32_t)magic1 != LINUX_REBOOT_MAGIC1 ||
        (second_magic != LINUX_REBOOT_MAGIC2 && second_magic != LINUX_REBOOT_MAGIC2A &&
         second_magic != LINUX_REBOOT_MAGIC2B && second_magic != LINUX_REBOOT_MAGIC2C))
        return -EINVAL;
    char restart_argument[RESTART2_ARGUMENT_BYTES];
    switch ((uint32_t)command) {
    case LINUX_REBOOT_CMD_CAD_ON:
    case LINUX_REBOOT_CMD_CAD_OFF:
        return 0;   /* Ctrl+Alt+Del is not routed to init yet: both settings behave alike */
    case LINUX_REBOOT_CMD_RESTART2:
        restart_argument[sizeof(restart_argument) - 1] = '\0';
        if (copy_string_from_user(restart_argument, argument, sizeof(restart_argument) - 1) < 0) return -EFAULT;
        vfs_sync_all();
        serial_puts("reboot: Restarting system with command '");
        serial_puts(restart_argument);
        serial_puts("'\n");
        acpi_reset();
        return 0;
    case LINUX_REBOOT_CMD_RESTART:
        vfs_sync_all();   /* device_shutdown flushes the disk caches */
        serial_puts("reboot: Restarting system\n");
        acpi_reset();
        return 0;
    case LINUX_REBOOT_CMD_HALT:
        vfs_sync_all();
        machine_halt();
    case LINUX_REBOOT_CMD_POWER_OFF:
        vfs_sync_all();
        serial_puts("reboot: Power down\n");
        firmware_shutdown();
        return 0;
    case LINUX_REBOOT_CMD_KEXEC:
        if (!kexec_image_loaded()) return -EINVAL;
        kexec_reboot();
    default:
        return -EINVAL;
    }
}

/* kexec_load_check plus the architecture test; a crash kernel needs crashkernel= memory, which is never reserved. */
static int64_t sys_kexec_load(uint64_t entry, uint64_t segment_count, uint64_t segments_address, uint64_t flags) {
    if (!caller_may_boot()) return -EPERM;
    if ((flags & KEXEC_FLAGS) != (flags & ~(uint64_t)KEXEC_ARCH_MASK)) return -EINVAL;
    if (segment_count > KEXEC_SEGMENT_MAX) return -EINVAL;
    uint64_t architecture = flags & KEXEC_ARCH_MASK;
    if (architecture != KEXEC_ARCH_X86_64 && architecture != KEXEC_ARCH_DEFAULT) return -EINVAL;
    kexec_segment_t segments[KEXEC_SEGMENT_MAX];
    if (copy_from_user(segments, segments_address, segment_count * sizeof(kexec_segment_t)) < 0) return -EFAULT;
    if ((flags & KEXEC_ON_CRASH) && segment_count) return -EADDRNOTAVAIL;
    if (flags & KEXEC_ON_CRASH) return 0;
    return kexec_image_load(entry, segments, segment_count);
}

void linux_register_reboot_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 169, sys_reboot);
    SYSCALL(table, 246, sys_kexec_load);
}
