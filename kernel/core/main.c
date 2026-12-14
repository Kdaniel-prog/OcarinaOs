#include "bus/pci.h"
#include <stdint.h>
#include <stddef.h>
#include "platform/serial.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "display/virtio_gpu.h"
#include "platform/limine_requests.h"
#include "platform/acpi.h"
#include "platform/acpi_interpreter.h"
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
#include "../../kernel/lib/random.h"
#include "../../kernel/mm/kernel_stack.h"
#include "stack_protector.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/linux/syscall.h"
#include "../../kernel/linux/task.h"
#include "../../kernel/windows/pe_loader.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/vfs/procfs.h"
#include "../../kernel/vfs/sysfs.h"
#include "../../kernel/vfs/disk_mount.h"
#include "../../kernel/macos/macho_loader.h"
#include "../../kernel/boot/boot_flow.h"
#include "kernel_services.h"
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


/* ── Post-splash launcher (called by boot_flow after the countdown): init starts every Linux program ── */
static void post_splash_launch(void) {
    char path[INIT_PATH_MAXIMUM];
    init_path_from_command_line(path);
    serial_puts("[OcarinaOs] Starting ");
    serial_puts(path);
    serial_puts("\n");
    int result = linux_start_init(path);
    if (result == 0) return;
    serial_puts("[OcarinaOs] cannot start init: error ");
    serial_put_decimal((uint64_t)-result);
    serial_puts(": kernel panic\n");
    for (;;) __asm__ volatile ("cli; hlt");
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


/* ── Kernel entry point ─────────────────────────────────────────────────── */
void __attribute__((no_stack_protector)) kmain(void) {
    serial_init();
    fb_set_silent(1);

    /* ── Hardware init ──────────────────────────────────────────────── */
    if (!limine_memmap_request.response)
        { serial_puts("[PMM] FATAL: no memmap\n"); for (;;) __asm__("hlt"); }
    if (!limine_hhdm_request.response)
        { serial_puts("[VMM] FATAL: no HHDM\n");   for (;;) __asm__("hlt"); }
    if (!LIMINE_BASE_REVISION_SUPPORTED)
        { serial_puts("[BOOT] FATAL: the bootloader does not support Limine base revision 3\n"); for (;;) __asm__("hlt"); }

    pmm_init(limine_memmap_request.response, limine_hhdm_request.response->offset);
    vmm_init(limine_hhdm_request.response->offset);
    kernel_stack_initialize();
    cpu_initialize_current(0);
    idt_initialize();
    exception_table_initialize();
    heap_init();

    /* ── Interrupt controllers and system tick (ACPI MADT → LAPIC + IOAPIC) ── */
    if (!acpi_initialize())
        { serial_puts("[ACPI] FATAL: no MADT, interrupts cannot be routed\n"); for (;;) __asm__("hlt"); }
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

    pci_initialize();
    acpi_interpreter_initialize();   /* before any driver: INTx routing needs the _PRT tables */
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

    /* ── VFS ────────────────────────────────────────────────────────── */
    ramfs_init();
    vfs_init();
    vfs_mount("/", ramfs_root());
    boot_splash_step(46, "Mounting virtual filesystem...");

    vnode_t *sys_dir  = ramfs_mkdir(ramfs_root(), "sys");  sysfs_initialize(sys_dir);   /* before devfs: DRM adds its devices */
    vnode_t *dev_dir  = ramfs_mkdir(ramfs_root(), "dev");  devfs_init(dev_dir);
    vnode_t *proc_dir = ramfs_mkdir(ramfs_root(), "proc"); procfs_init(proc_dir);
    ramfs_mkdir(ramfs_root(), "run");   /* init creates /run/ocarina */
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

    /* Modules: cmdline "<name>" → /boot/<name>, "lib:<name>" → /lib/x86_64-linux-gnu/
     *                       cmdline "ld:<name>"  → same + /lib64/ (for ld.so) */
    if (limine_module_request.response) {
        uint64_t nmod = limine_module_request.response->module_count;
        for (uint64_t i = 0; i < nmod; i++) {
            struct limine_file *lm = limine_module_request.response->modules[i];
            if (!lm || !lm->cmdline) continue;
            const char *cmd = lm->cmdline;
            int is_lib = (cmd[0]=='l' && cmd[1]=='i' && cmd[2]=='b' && cmd[3]==':');
            int is_ld  = (cmd[0]=='l' && cmd[1]=='d'  && cmd[2]==':');
            if (cmd[0] == '/') { module_install_at_path(cmd, lm); continue; }
            if (!is_lib && !is_ld) {
                if (boot_dir) ramfs_create_bigfile(boot_dir, cmd, lm->address, (uint64_t)lm->size);
                continue;
            }
            const char *fname = is_lib ? cmd + 4 : cmd + 3;
            if (lib_gnu)   ramfs_create_bigfile(lib_gnu,   fname, lm->address, (uint64_t)lm->size);
            if (is_ld && lib64_dir)
                           ramfs_create_bigfile(lib64_dir, fname, lm->address, (uint64_t)lm->size);
            serial_puts("[VFS] lib: /lib/x86_64-linux-gnu/"); serial_puts(fname); serial_puts("\n");
        }
    }
    boot_splash_step(66, "Loading shared libraries...");

    /* Storage and audio drivers sleep on their completion interrupts (see docs/drivers/storage.md). */
    ata_initialize();
    ahci_initialize();
    nvme_initialize();
    virtio_block_initialize();
    sound_initialize();
    disk_mount_all();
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
    usb_initialize();

    sched_idle();
}
