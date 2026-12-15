#include "bus/pci.h"
#include "bus/virtio.h"
#include "platform/acpi_bus.h"
#include <stdint.h>
#include <stddef.h>
#include "platform/serial.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "display/virtio_gpu.h"
#include "platform/limine_requests.h"
#include "platform/acpi.h"
#include "platform/acpi_interpreter.h"
#include "cpu/cpu_idle.h"
#include "platform/cpu_frequency.h"
#include "platform/thermal.h"
#include "cpu/idt.h"
#include "cpu/exception_table.h"
#include "cpu/local_apic.h"
#include "cpu/smp.h"
#include "cpu/cpu.h"
#include "cpu/tlb.h"
#include "platform/io_apic.h"
#include "platform/system_timer.h"
#include "input/kbd.h"
#include "input/mouse.h"
#include "usb/usb.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/dma.h"
#include "../../kernel/lib/random.h"
#include "../../kernel/mm/kernel_stack.h"
#include "stack_protector.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/linux/syscall.h"
#include "../../kernel/linux/task.h"
#include "../../kernel/linux/cgroup.h"
#include "../../kernel/windows/pe_loader.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/vfs/procfs.h"
#include "../../kernel/linux/process_files.h"
#include "../../kernel/linux/memory_reclaim.h"
#include "../../kernel/linux/out_of_memory.h"
#include "../../kernel/mm/zram.h"
#include "../../kernel/mm/reclaim.h"
#include "../../kernel/vfs/sysfs.h"
#include "../../kernel/vfs/pstore.h"
#include "../../kernel/vfs/disk_mount.h"
#include "../../kernel/vfs/root_mount.h"
#include "../../kernel/macos/macho_loader.h"
#include "../../kernel/boot/boot_flow.h"
#include "kernel_services.h"
#include "panic.h"
#include "../../kernel/wayland/wayland.h"
#include "core/net.h"
#include "net/network_driver.h"
#include "storage/ata.h"
#include "storage/ahci.h"
#include "storage/nvme.h"
#include "storage/virtio_block.h"
#include "audio/sound_card.h"
#include "../../kernel/linux_compatibility/linux_compatibility.h"

#define INIT_DEFAULT_PATH   "/sbin/init"
#define INIT_ARGUMENT       "init="
#define INIT_PATH_MAXIMUM   128
#define KERNEL_IMAGE_NAME   "ocarina.elf"

/* The value of init= on the kernel command line (like Linux), else /sbin/init. */
static void init_path_from_command_line(char *path) {
    struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    const char *command_line = response && response->kernel_file ? response->kernel_file->cmdline : NULL;
    const char *source = INIT_DEFAULT_PATH;
    for (const char *cursor = command_line; cursor && *cursor; cursor++) {
        if (cursor != command_line && cursor[-1] != ' ') continue;
        const char *key = INIT_ARGUMENT, *value = cursor;
        while (*key && *value == *key) { key++; value++; }
        if (!*key) { source = value; break; }
    }
    size_t length = 0;
    while (source[length] && source[length] != ' ' && length + 1 < INIT_PATH_MAXIMUM) { path[length] = source[length]; length++; }
    path[length] = '\0';
}

/* ── NT and Mach processes: image, stack and one thread ─────────────────── */
#define FOREIGN_STACK_PAGES        8
#define FOREIGN_STACK_START_OFFSET 16      /* RSP at entry, 16-byte aligned below the stack top */
#define USER_RFLAGS_INTERRUPTS_ON  0x202

typedef struct foreign_personality {
    personality_t personality;
    memory_tag_t  stack_tag;   /* the stack is charged like the image */
    int         (*load)(const void *data, size_t size, pagemap_t *pagemap, uint64_t *entry);
} foreign_personality_t;

static const foreign_personality_t windows_personality = { PERSONALITY_WINDOWS, MEMORY_TAG_WINDOWS, pe_load };
static const foreign_personality_t macos_personality   = { PERSONALITY_MACOS,   MEMORY_TAG_MACOS,   macho_load };

static void foreign_userspace_trampoline(void) {
    thread_t *thread = sched_current();
    vmm_switch_pagemap(thread->process->pagemap);
    uint64_t rip = thread->user_rip, rsp = thread->user_rsp;
    thread->user_rip = 0;
    thread->user_rsp = 0;
    linux_enter_userspace(rip, rsp, USER_RFLAGS_INTERRUPTS_ON);
}

/* The entry point is checked once here: IRETQ to a RIP outside user space would fault in ring 0 (SEC-1). */
static thread_t *foreign_thread_create(process_t *process, const foreign_personality_t *personality,
                                       const struct limine_file *module) {
    uint64_t entry = 0;
    if (personality->load(module->address, (size_t)module->size, process->pagemap, &entry) < 0) return NULL;
    if (!user_range_valid(entry, 1)) return NULL;
    vmm_page_range_t stack = { USER_STACK_TOP - FOREIGN_STACK_PAGES * VMM_PAGE_SIZE, FOREIGN_STACK_PAGES,
                               VMM_USER | VMM_WRITABLE | VMM_NX, personality->stack_tag };
    if (vmm_map_zeroed_pages(process->pagemap, &stack) < 0) return NULL;
    thread_t *thread = thread_create(process, foreign_userspace_trampoline);
    if (!thread) return NULL;
    thread->user_rip = entry;
    thread->user_rsp = USER_STACK_TOP - FOREIGN_STACK_START_OFFSET;
    return thread;
}

static void foreign_process_start(const foreign_personality_t *personality, const struct limine_file *module) {
    process_t *process = process_create(personality->personality);
    if (!process) return;
    thread_t *thread = foreign_thread_create(process, personality, module);
    if (thread) {
        sched_add_thread(thread);
        return;
    }
    serial_puts("[PROC] PE or Mach-O module not started: bad image or out of memory\n");
    process_release(process);
}

/* ── Module helper ──────────────────────────────────────────────────────── */
static struct limine_file *get_module(uint64_t idx) {
    if (!limine_module_request.response) return (void*)0;
    if (limine_module_request.response->module_count <= idx) return (void*)0;
    return limine_module_request.response->modules[idx];
}

/* Where each Limine module goes, chosen by its command-line prefix (see docs/filesystems.md). */
typedef struct {
    vnode_t *boot;       /* "<name>" -> /boot/<name> */
    vnode_t *library;    /* "lib:<name>" and "ld:<name>" -> /lib/x86_64-linux-gnu/<name> */
    vnode_t *loader;     /* "ld:<name>" also -> /lib64/<name> */
    vnode_t *firmware;   /* "firmware:<name>" -> /lib/firmware/<name> */
} module_directories_t;

/* The module name after prefix, or NULL when the command line does not start with it. */
static const char *module_name_after_prefix(const char *command_line, const char *prefix) {
    while (*prefix) if (*command_line++ != *prefix++) return NULL;
    return command_line;
}

/* Module command line "/a/b/c": a read-only ramfs file at that absolute path, directories created on the way. */
static void module_install_at_path(const char *path, const struct limine_file *module) {
    vnode_t *directory = ramfs_root();
    char component[VFS_NAME_MAX + 1];
    while (directory && *path) {
        while (*path == '/') path++;
        size_t length = 0;
        while (path[length] && path[length] != '/' && length < VFS_NAME_MAX) { component[length] = path[length]; length++; }
        component[length] = '\0';
        path += length;
        if (!*path) { ramfs_create_bigfile(directory, component, module->address, (uint64_t)module->size); return; }
        vnode_t *child = ramfs_child(directory, component);
        directory = child ? child : ramfs_mkdir(directory, component);
    }
}

static void boot_module_install(const module_directories_t *directories, const struct limine_file *module) {
    const char *command_line = module->cmdline;
    const char *name;
    if (command_line[0] == '/') {
        module_install_at_path(command_line, module);
        return;
    }
    if ((name = module_name_after_prefix(command_line, "firmware:"))) {
        if (directories->firmware) ramfs_create_bigfile(directories->firmware, name, module->address, module->size);
        serial_puts("[VFS] firmware: /lib/firmware/"); serial_puts(name); serial_puts("\n");
        return;
    }
    const char *loader_name = module_name_after_prefix(command_line, "ld:");
    name = loader_name ? loader_name : module_name_after_prefix(command_line, "lib:");
    if (!name) {
        if (directories->boot) ramfs_create_bigfile(directories->boot, command_line, module->address, module->size);
        return;
    }
    if (directories->library) ramfs_create_bigfile(directories->library, name, module->address, module->size);
    if (loader_name && directories->loader) ramfs_create_bigfile(directories->loader, name, module->address, module->size);
    serial_puts("[VFS] lib: /lib/x86_64-linux-gnu/"); serial_puts(name); serial_puts("\n");
}

static void boot_modules_install(const module_directories_t *directories) {
    if (!limine_module_request.response) return;
    for (uint64_t index = 0; index < limine_module_request.response->module_count; index++) {
        const struct limine_file *module = limine_module_request.response->modules[index];
        if (module && module->cmdline) boot_module_install(directories, module);
    }
}

/* The kernel file Limine loaded is /boot/ocarina.elf, so the installer can copy it to a new disk without a second copy in RAM. */
static void boot_kernel_image_install(vnode_t *boot_directory) {
    struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    if (!boot_directory || !response || !response->kernel_file) return;
    ramfs_create_bigfile(boot_directory, KERNEL_IMAGE_NAME, response->kernel_file->address, response->kernel_file->size);
}

/* ── Post-splash launcher (called by boot_flow after the countdown): init starts every Linux program ── */
static void post_splash_launch(void) {
    char path[INIT_PATH_MAXIMUM];
    init_path_from_command_line(path);
    serial_puts("[OcarinaOs] Starting ");
    serial_puts(path);
    serial_puts("\n");
    int result = linux_start_init(path);
    if (result == 0) return;
    kernel_panic("cannot start init: error %d", -result);
}


/* ── Kernel entry point ─────────────────────────────────────────────────── */
void __attribute__((no_stack_protector)) kmain(void) {
    serial_init();
    fb_set_silent(1);

    /* ── Hardware init ──────────────────────────────────────────────── */
    if (!limine_memmap_request.response) kernel_panic("no memory map from the bootloader");
    if (!limine_hhdm_request.response) kernel_panic("no higher-half direct map from the bootloader");
    if (!LIMINE_BASE_REVISION_SUPPORTED) kernel_panic("the bootloader does not support Limine base revision 3");

    pstore_reserve_memory();
    pmm_init(limine_memmap_request.response, limine_hhdm_request.response->offset);
    vmm_init(limine_hhdm_request.response->offset);
    kernel_stack_initialize();
    if (linux_compatibility_initialize) linux_compatibility_vmemmap_reserve();
    cpu_initialize_current(0);
    idt_initialize();
    exception_table_initialize();
    heap_init();

    /* ── Interrupt controllers and system tick (ACPI MADT → LAPIC + IOAPIC) ── */
    if (!acpi_initialize()) kernel_panic("no ACPI MADT, interrupts cannot be routed");
    local_apic_initialize_bootstrap(acpi_platform()->local_apic_physical_address);
    io_apic_initialize();
    system_timer_initialize();
    random_initialize();
    stack_protector_initialize();
    tlb_initialize();
    sched_init();
    smp_initialize(sched_idle);
    sched_self_test();

    /* ── Framebuffer — use whatever QEMU/Limine negotiated ─────────── */
    if (limine_fb_request.response &&
        limine_fb_request.response->framebuffer_count > 0) {
        struct limine_framebuffer *fb = limine_fb_request.response->framebuffers[0];
        fb_init(fb->address, fb->width, fb->height, fb->pitch, fb->bpp);
        serial_puts("[FB] native resolution accepted.\n");
    }

    /* ── Boot splash: draw static frame now that FB is ready ────────── */
    boot_splash_init();
    boot_splash_step(5, "Initializing display...");

    /* ── VFS and /sys first: every device enumerated from here on appears in the driver model ── */
    ramfs_init();
    vfs_init();
    vfs_mount("/", ramfs_root());
    vnode_t *sys_dir  = ramfs_mkdir(ramfs_root(), "sys");  sysfs_initialize(sys_dir);
    pstore_initialize(sys_dir);
    device_power_initialize();
    device_uevent_initialize();
    cpu_devices_initialize();

    pci_initialize();
    virtio_bus_initialize();
    acpi_interpreter_initialize();   /* before any driver: INTx routing needs the _PRT tables */
    acpi_bus_initialize();
    cpu_idle_initialize();           /* C-states come from _CST */
    cpu_idle_sysfs_initialize();
    virtio_gpu_init();   /* no-op if no virtio-gpu device */
    boot_splash_step(10, "Detecting graphics adapter...");

    keyboard_initialize();
    boot_splash_step(16, "Keyboard controller...");

    mouse_initialize();
    mouse_irq_enable();
    boot_splash_step(22, "Mouse controller...");

    boot_splash_step(28, "Process scheduler...");

    /* ── Syscall dispatch ───────────────────────────────────────────── */
    linux_syscall_init();
    boot_splash_step(34, "Linux ELF personality...");

    nt_syscall_init();
    boot_splash_step(40, "Windows PE personality...");

    boot_splash_step(46, "Mounting virtual filesystem...");

    vnode_t *dev_dir  = ramfs_mkdir(ramfs_root(), "dev");  devfs_init(dev_dir);
    acpi_events_initialize();   /* the buttons are evdev nodes */
    vnode_t *proc_dir = ramfs_mkdir(ramfs_root(), "proc"); procfs_init(proc_dir);
    linux_process_files_initialize(proc_dir);
    cgroup_initialize();   /* after /sys and /proc: mounts /sys/fs/cgroup, adds /proc/self/cgroup */
    ramfs_mkdir(ramfs_root(), "run");   /* init creates /run/ocarina */
    ramfs_mkdir(ramfs_root(), "mnt");   /* volumes mount at /mnt/<device> */
    boot_splash_step(52, "Device and proc filesystems...");

    /* ── Standard filesystem layout ─────────────────────────────── */
    vnode_t *lib_dir   = ramfs_mkdir(ramfs_root(), "lib");
    vnode_t *lib64_dir = ramfs_mkdir(ramfs_root(), "lib64");
    vnode_t *tmp_dir   = ramfs_mkdir(ramfs_root(), "tmp");
    vnode_t *usr_dir   = ramfs_mkdir(ramfs_root(), "usr");
    vnode_t *etc_dir   = ramfs_mkdir(ramfs_root(), "etc");
    vnode_t *boot_dir  = ramfs_mkdir(ramfs_root(), "boot");   /* Limine modules by command line */
    vnode_t *lib_gnu   = (void*)0;
    if (lib_dir) lib_gnu = ramfs_mkdir(lib_dir, "x86_64-linux-gnu");
    if (usr_dir) {
        vnode_t *ul = ramfs_mkdir(usr_dir, "lib");
        if (ul) ramfs_mkdir(ul, "x86_64-linux-gnu");
        ramfs_mkdir(usr_dir, "bin");
    }
    (void)tmp_dir;
    if (etc_dir) {
        ramfs_create_file(etc_dir, "hostname", "ocarina\n", 8);
        /* /etc/resolv.conf comes from the DHCP lease (kernel/net/core/dhcp.c). */
        ramfs_create_file(etc_dir, "hosts",
            "127.0.0.1 localhost\n127.0.1.1 ocarina\n::1 localhost\n", 52);
        ramfs_create_file(etc_dir, "nsswitch.conf",
            "hosts: files dns\npasswd: files\ngroup: files\n", 45);
        ramfs_create_file(etc_dir, "ld.so.conf",
            "/lib/x86_64-linux-gnu\n/lib64\n/usr/lib/x86_64-linux-gnu\n", 55);
    }
    boot_splash_step(58, "File system layout...");

    module_directories_t module_directories = {
        .boot = boot_dir, .library = lib_gnu, .loader = lib64_dir,
        .firmware = lib_dir ? ramfs_mkdir(lib_dir, "firmware") : NULL,
    };
    boot_modules_install(&module_directories);
    boot_kernel_image_install(boot_dir);
    boot_splash_step(66, "Loading shared libraries...");

    /* Storage and audio drivers sleep on their completion interrupts (see docs/drivers/storage.md). */
    ata_initialize();
    ahci_initialize();
    nvme_initialize();
    virtio_block_initialize();
    sound_initialize();
    root_filesystem_mount();   /* the disk drivers have run, nothing uses the files yet */
    disk_mount_all();
    cpu_frequency_initialize();   /* after /sys exists and the CPUs are up */
    cpu_frequency_self_test();
    thermal_initialize();         /* after cpufreq: passive cooling clamps it; after the mounts: _CRT flushes them */
    boot_splash_step(80, "Storage and audio...");

    /* ── Networking ─────────────────────────────────────────────────── */
    network_drivers_probe_all();
    net_init();
    boot_splash_step(84, "Network stack...");

    /* ── Wayland compositor server ───────────────────────────────────── */
    wayland_init();
    boot_splash_step(92, "Wayland compositor server...");

    if (linux_compatibility_initialize) linux_compatibility_initialize();
    else serial_puts("[linux] driver compatibility layer: no Linux drivers built in\n");

    dma_self_test();
    vmm_mmio_self_test();
    vmm_check_kernel_mappings();
    serial_puts("[OcarinaOs] All subsystems ready.\n");
    stack_self_test_start();
    boot_splash_step(100, "Starting userspace...");

    /* ── Launch userspace modules ───────────────────────────────────── */
    struct limine_file *m;

    /* Linux programs are services of init (docs/init.md); execve has no PE or Mach-O loader, so the kernel starts these. */
    /* 1: wintest.exe (Windows PE), twice: the boot test checks that handles never cross processes. */
    if ((m = get_module(1))) {
        foreign_process_start(&windows_personality, m);
        foreign_process_start(&windows_personality, m);
    }
    /* 2: mactest (Mach-O) */
    if ((m = get_module(2))) foreign_process_start(&macos_personality, m);
    boot_flow_set_post_splash(post_splash_launch);

    /* ── Boot splash thread ─────────────────────────────────────────── */
    kernel_thread_start(boot_flow_run);
    kernel_services_start();
    reclaim_initialize();
    linux_memory_reclaim_initialize();
    linux_out_of_memory_initialize();
    zram_initialize();
    usb_initialize();

    sched_idle();
}
