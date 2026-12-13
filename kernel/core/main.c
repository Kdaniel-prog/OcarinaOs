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
#include "../../kernel/windows/handle.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/vfs/procfs.h"
#include "../../kernel/vfs/sysfs.h"
#include "../../kernel/vfs/disk_mount.h"
#include "../../kernel/ipc/ipc_bridge.h"
#include "../../kernel/macos/macho_loader.h"
#include "../../kernel/macos/mach_syscall.h"
#include "../../kernel/boot/boot_flow.h"
#include "kernel_services.h"
#include "../../kernel/wayland/wayland.h"
#include "../../kernel/net/core/net.h"
#include "net/network_driver.h"
#include "storage/ata.h"
#include "storage/ahci.h"
#include "storage/nvme.h"
#include "storage/virtio_block.h"
#include "audio/sound_card.h"
#include "../../kernel/linux_compatibility/linux_compatibility.h"

static void serial_hex64(uint64_t val) {
    static const char h[] = "0123456789ABCDEF";
    char buf[17]; buf[16] = '\0';
    for (int i = 15; i >= 0; i--) { buf[i] = h[val & 0xF]; val >>= 4; }
    serial_puts(buf);
}

#define AUTOSTART_PATH "/mnt/sda/ocarina-autostart"   /* Linux program or script run at boot when present */

/* ── User-space stack layout (shared by all personalities) ─────────────── */
#define USER_STACK_PAGES 8ULL
#define USER_STACK_TOP   0x00007FFFFFFFF000ULL
#define USER_STACK_BASE  (USER_STACK_TOP - USER_STACK_PAGES * 4096ULL)

/* ── Trampolines ────────────────────────────────────────────────────────── */
static void windows_userspace_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;
    vmm_switch_pagemap(proc->pagemap);
    uint64_t rip = t->user_rip, rsp = t->user_rsp;
    t->user_rip = 0; t->user_rsp = 0;
    serial_puts("[PE] entry=0x"); serial_hex64(rip); serial_puts("\n");
    linux_enter_userspace(rip, rsp, 0x202);
}

static void macos_userspace_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;
    vmm_switch_pagemap(proc->pagemap);
    uint64_t rip = t->user_rip, rsp = t->user_rsp;
    t->user_rip = 0; t->user_rsp = 0;
    serial_puts("[Mach] entry=0x"); serial_hex64(rip); serial_puts("\n");
    linux_enter_userspace(rip, rsp, 0x202);
}

/* ── Process launchers ──────────────────────────────────────────────────── */
static void map_user_stack(pagemap_t *pm) {
    for (uint64_t i = 0; i < USER_STACK_PAGES; i++) {
        void *phys = pmm_alloc();
        if (!phys) return;
        uint64_t virt = USER_STACK_BASE + i * 4096ULL;
        vmm_map_page(pm, virt, (uint64_t)phys, VMM_USER | VMM_WRITABLE | VMM_NX);
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }
}

/* Starts a Linux program (Limine modules live in /boot, see below) with the default environment. */
static void linux_start(const char *path) {
    static const char *const environment[] = { "XDG_RUNTIME_DIR=/tmp", "HOME=/", "PATH=/usr/bin:/bin", (void*)0 };
    const char *const arguments[] = { path, (void*)0 };
    linux_spawn(path, arguments, environment);
}

static void windows_exec(const void *pe_data, size_t pe_size) {
    process_t *proc = process_create(PERSONALITY_WINDOWS);
    if (!proc) return;
    pe_load_result_t res;
    if (pe_load(pe_data, pe_size, proc->pagemap, &res) != 0) return;
    map_user_stack(proc->pagemap);
    proc->pdata.windows.handle_table = handle_table_create();
    proc->pdata.windows.image_base   = res.image_base;
    thread_t *t = thread_create(proc, windows_userspace_trampoline);
    if (!t) return;
    t->user_rip = res.entry;
    t->user_rsp = USER_STACK_TOP - 16ULL;
    sched_add_thread(t);
    serial_puts("[PE] Windows ELF queued.\n");
}

static void macos_exec(const void *data, size_t size) {
    process_t *proc = process_create(PERSONALITY_MACOS);
    if (!proc) return;
    macho_load_result_t res;
    if (macho_load(data, size, proc->pagemap, &res) != 0) return;
    map_user_stack(proc->pagemap);
    proc->pdata.macos.mmap_next = 0x7F0000000000ULL;
    thread_t *t = thread_create(proc, macos_userspace_trampoline);
    if (!t) return;
    t->user_rip = res.entry;
    t->user_rsp = USER_STACK_TOP - 16ULL;
    sched_add_thread(t);
    serial_puts("[Mach] macOS ELF queued.\n");
}

/* ── Module helper ──────────────────────────────────────────────────────── */
static struct limine_file *get_module(uint64_t idx) {
    if (!limine_module_request.response) return (void*)0;
    if (limine_module_request.response->module_count <= idx) return (void*)0;
    return limine_module_request.response->modules[idx];
}


/* ── Post-splash launcher (called by boot_flow after the countdown) ─────── */
static void post_splash_launch(void) {
    serial_puts("[OcarinaOs] Starting compositor.\n");
    linux_start("/boot/compositor");
    linux_start("/boot/setup");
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
    vnode_t *run_dir  = ramfs_mkdir(ramfs_root(), "run");
    if (run_dir) ramfs_mkdir(run_dir, "ocarina");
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
        ramfs_create_file(etc_dir, "hosts",
            "127.0.0.1 localhost\n::1 localhost\n10.0.2.15 ocarina\n", 52);
        ramfs_create_file(etc_dir, "resolv.conf",
            "nameserver 10.0.2.3\n", 20);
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

    ipc_bridge_init();
    boot_splash_step(72, "IPC bridge...");

    mach_syscall_init();
    boot_splash_step(76, "macOS Mach-O personality...");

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

    /* 0: hello (Linux ELF smoke-test) */
    linux_start("/boot/hello");
    /* A disk can carry a boot script (used by make test, see docs/filesystems.md). */
    vnode_t *autostart;
    if (vfs_lookup(AUTOSTART_PATH, &autostart) == 0) {
        vnode_release(autostart);
        linux_start(AUTOSTART_PATH);
    }
    /* 1: wintest.exe (Windows PE) */
    if ((m = get_module(1))) windows_exec(m->address, (size_t)m->size);
    /* 2: mactest (Mach-O) */
    if ((m = get_module(2))) macos_exec(m->address, (size_t)m->size);
    /* drm_test: DRM/KMS + virgl smoke test (see docs/drivers/graphics.md) */
    linux_start("/boot/drm_test");
    /* alsa_test: /dev/snd mixer, PCM playback and timer smoke test (see docs/drivers/audio.md) */
    linux_start("/boot/alsa_test");
    /* 3, 4: compositor and setup start after the splash; 5: terminal is started on demand. */
    boot_flow_set_post_splash(post_splash_launch);

    /* ── Boot splash thread ─────────────────────────────────────────── */
    kernel_thread_start(boot_flow_run);
    kernel_services_start();
    usb_initialize();

    sched_idle();
}
