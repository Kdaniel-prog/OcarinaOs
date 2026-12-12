#include "bus/pci.h"
#include <stdint.h>
#include <stddef.h>
#include "platform/serial.h"
#include "display/fb.h"
#include "display/gfx.h"
#include "display/virtio_gpu.h"
#include "platform/limine_requests.h"
#include "platform/acpi.h"
#include "cpu/idt.h"
#include "cpu/local_apic.h"
#include "cpu/smp.h"
#include "platform/io_apic.h"
#include "platform/system_timer.h"
#include "cpu/gdt.h"
#include "input/kbd.h"
#include "input/mouse.h"
#include "usb/usb.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/linux/syscall.h"
#include "../../kernel/linux/elf_loader.h"
#include "../../kernel/linux/fd.h"
#include "../../kernel/windows/pe_loader.h"
#include "../../kernel/windows/handle.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/vfs/ramfs.h"
#include "../../kernel/vfs/devfs.h"
#include "../../kernel/vfs/procfs.h"
#include "../../kernel/ipc/ipc_bridge.h"
#include "../../kernel/macos/macho_loader.h"
#include "../../kernel/macos/mach_syscall.h"
#include "../../kernel/boot/boot_flow.h"
#include "../../kernel/wayland/wayland.h"
#include "../../kernel/net/core/net.h"
#include "net/network_driver.h"
#include "storage/ata.h"
#include "storage/ahci.h"
#include "storage/nvme.h"
#include "storage/virtio_block.h"
#include "audio/sound.h"
#include "../../kernel/linux_compatibility/linux_compatibility.h"

extern void linux_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);

static void serial_hex64(uint64_t val) {
    static const char h[] = "0123456789ABCDEF";
    char buf[17]; buf[16] = '\0';
    for (int i = 15; i >= 0; i--) { buf[i] = h[val & 0xF]; val >>= 4; }
    serial_puts(buf);
}

/* ── User-space stack layout (shared by all personalities) ─────────────── */
#define USER_STACK_PAGES 8ULL
#define USER_STACK_TOP   0x00007FFFFFFFF000ULL
#define USER_STACK_BASE  (USER_STACK_TOP - USER_STACK_PAGES * 4096ULL)

/* ── Trampolines ────────────────────────────────────────────────────────── */
static void linux_userspace_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;
    vmm_switch_pagemap(proc->pagemap);
    uint64_t rip = t->user_rip, rsp = t->user_rsp;
    t->user_rip = 0; t->user_rsp = 0;
    serial_puts("[EXEC] entry=0x"); serial_hex64(rip); serial_puts("\n");
    linux_enter_userspace(rip, rsp, 0x202);
}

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

/* Load PT_INTERP (ld-linux.so.2) from VFS and map it into proc's address space.
 * Returns the interpreter's entry point, or 0 on failure. */
static uint64_t load_interp(const char *interp_path, process_t *proc,
                             uint64_t *interp_base_out) {
    vnode_t *ivn = NULL;
    if (vfs_open(interp_path, 0, &ivn) != 0 || !ivn) {
        serial_puts("[EXEC] PT_INTERP not in VFS: "); serial_puts(interp_path); serial_puts("\n");
        return 0;
    }
    uint64_t isz = (uint64_t)ivn->size;
    if (isz == 0) { vfs_close(ivn); return 0; }

    uint8_t *ibuf = (uint8_t *)kmalloc((size_t)isz);
    if (!ibuf) { vfs_close(ivn); return 0; }

    vfs_read(ivn, ibuf, 0, isz);
    vfs_close(ivn);

    elf_load_result_t ir;
    uint64_t ibase = 0x7FD000000000ULL;
    int rc = elf_load_at(ibuf, (size_t)isz, proc->pagemap, ibase, &ir);
    kfree(ibuf);
    if (rc != 0) {
        serial_puts("[EXEC] PT_INTERP ELF load failed\n");
        return 0;
    }
    *interp_base_out = ibase;
    serial_puts("[EXEC] ld.so loaded @ 0x7FD000000000\n");
    return ir.entry;
}

/* Launch a Linux ELF with the given argv[] and envp[] arrays.
 * Automatically detects PT_INTERP and loads ld.so from VFS if present. */
static void linux_exec_args(const void *elf_data, size_t elf_size,
                             const char *const *argv, const char *const *envp) {
    process_t *proc = process_create(PERSONALITY_LINUX);
    if (!proc) return;
    elf_load_result_t res;
    if (elf_load(elf_data, elf_size, proc->pagemap, &res) != 0) return;
    map_user_stack(proc->pagemap);
    proc->pdata.linux.uid         = 1000;
    proc->pdata.linux.gid         = 1000;
    proc->pdata.linux.brk_start   = res.brk_start;
    proc->pdata.linux.brk_current = res.brk_start;
    proc->pdata.linux.mmap_next   = 0x7F0000000000ULL;
    proc->pdata.linux.fdt         = fd_table_create();

    /* ── Handle PT_INTERP (dynamic linker) ── */
    uint64_t interp_base = 0;
    uint64_t entry = res.entry;
    if (res.interp[0]) {
        uint64_t ie = load_interp(res.interp, proc, &interp_base);
        if (ie) entry = ie;
    }

    /* Build the Linux startup stack (argc, argv[], envp[], auxv) */
    static const char *empty_argv[] = { "ocarina", (void*)0 };
    static const char *empty_envp[] = { "XDG_RUNTIME_DIR=/tmp",
                                         "HOME=/",
                                         "PATH=/usr/bin:/bin",
                                         (void*)0 };
    const char *const *av = argv ? argv : empty_argv;
    const char *const *ev = envp ? envp : empty_envp;
    uint64_t init_rsp = elf_setup_stack(proc->pagemap, USER_STACK_TOP,
                                        av, ev, &res, interp_base);

    thread_t *t = thread_create(proc, linux_userspace_trampoline);
    if (!t) return;
    t->user_rip = entry;
    t->user_rsp = init_rsp;
    sched_add_thread(t);
    serial_puts("[EXEC] Linux ELF queued.\n");
}

static void linux_exec(const void *elf_data, size_t elf_size) {
    linux_exec_args(elf_data, elf_size, (void*)0, (void*)0);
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
    proc->pdata.macos.fdt       = fd_table_create();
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

/* Modules appended after the indexed ones are found by their cmdline. */
static struct limine_file *module_find(const char *cmdline) {
    if (!limine_module_request.response) return (void*)0;
    for (uint64_t index = 0; index < limine_module_request.response->module_count; index++) {
        struct limine_file *module = limine_module_request.response->modules[index];
        const char *candidate = module ? module->cmdline : (void*)0;
        uint64_t position = 0;
        while (candidate && candidate[position] && candidate[position] == cmdline[position]) position++;
        if (candidate && candidate[position] == cmdline[position]) return module;
    }
    return (void*)0;
}

/* ── Post-splash launcher (called by boot_flow after the countdown) ─────── */
static void   *g_comp_addr  = (void*)0; static size_t g_comp_size  = 0;
static void   *g_setup_addr = (void*)0; static size_t g_setup_size = 0;

static void post_splash_launch(void) {
    serial_puts("[OcarinaOs] Starting compositor.\n");
    if (g_comp_addr)  linux_exec(g_comp_addr,  g_comp_size);
    if (g_setup_addr) linux_exec(g_setup_addr, g_setup_size);
}

/* Network, USB and Wayland service loop; runs as a normal thread so busy clients cannot starve it (see docs/architecture.md). */
static void kernel_services_thread(void) {
    for (;;) {
        net_tick();
        usb_poll();
        wayland_tick();
        sched_yield();
    }
}

static void kernel_thread_start(void (*entry)(void)) {
    process_t *process = process_create(PERSONALITY_KERNEL);
    if (!process) return;
    thread_t *thread = thread_create(process, entry);
    if (thread) sched_add_thread(thread);
}

/* ── Kernel entry point ─────────────────────────────────────────────────── */
void kmain(void) {
    serial_init();
    fb_set_silent(1);

    /* ── Hardware init ──────────────────────────────────────────────── */
    if (!limine_memmap_request.response)
        { serial_puts("[PMM] FATAL: no memmap\n"); for (;;) __asm__("hlt"); }
    if (!limine_hhdm_request.response)
        { serial_puts("[VMM] FATAL: no HHDM\n");   for (;;) __asm__("hlt"); }

    pmm_init(limine_memmap_request.response, limine_hhdm_request.response->offset);
    vmm_init(limine_hhdm_request.response->offset);
    gdt_initialize_cpu(0);
    idt_initialize();

    /* ── Enable SSE/SSE2 for userspace (CR4.OSFXSR + CR4.OSXMMEXCPT) ── */
    __asm__ volatile(
        "mov %%cr4, %%rax\n"
        "or  $(1 << 9),  %%rax\n"   /* OSFXSR  — FXSAVE/FXRSTOR + SSE  */
        "or  $(1 << 10), %%rax\n"   /* OSXMMEXCPT — SSE #XM exceptions  */
        "mov %%rax, %%cr4\n"
        ::: "rax"
    );
    heap_init();

    /* ── Interrupt controllers and system tick (ACPI MADT → LAPIC + IOAPIC) ── */
    if (!acpi_initialize())
        { serial_puts("[ACPI] FATAL: no MADT, interrupts cannot be routed\n"); for (;;) __asm__("hlt"); }
    local_apic_initialize_bootstrap(acpi_platform()->local_apic_physical_address);
    io_apic_initialize();
    system_timer_initialize();
    smp_initialize();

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
    virtio_gpu_init();   /* no-op if no virtio-gpu device */
    boot_splash_step(10, "Detecting graphics adapter...");

    keyboard_initialize();
    boot_splash_step(16, "Keyboard controller...");

    mouse_initialize();
    mouse_irq_enable();
    boot_splash_step(22, "Mouse controller...");

    sched_init();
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

    /* Register lib modules: cmdline "lib:<name>" → /lib/x86_64-linux-gnu/
     *                       cmdline "ld:<name>"  → same + /lib64/ (for ld.so) */
    if (limine_module_request.response) {
        uint64_t nmod = limine_module_request.response->module_count;
        for (uint64_t i = 0; i < nmod; i++) {
            struct limine_file *lm = limine_module_request.response->modules[i];
            if (!lm || !lm->cmdline) continue;
            const char *cmd = lm->cmdline;
            int is_lib = (cmd[0]=='l' && cmd[1]=='i' && cmd[2]=='b' && cmd[3]==':');
            int is_ld  = (cmd[0]=='l' && cmd[1]=='d'  && cmd[2]==':');
            if (!is_lib && !is_ld) continue;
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

    /* Storage and audio drivers poll for completion until MSI exists (see docs/drivers/storage.md). */
    ata_initialize();
    ahci_initialize();
    nvme_initialize();
    virtio_block_initialize();
    sound_initialize();
    boot_splash_step(80, "Storage and audio...");

    /* ── Networking ─────────────────────────────────────────────────── */
    network_drivers_probe_all();
    net_init();
    boot_splash_step(84, "Network stack...");

    /* ── Wayland compositor server ───────────────────────────────────── */
    wayland_init();
    boot_splash_step(92, "Wayland compositor server...");

    linux_compatibility_initialize();

    serial_puts("[OcarinaOs] All subsystems ready.\n");
    boot_splash_step(100, "Starting userspace...");

    /* ── Launch userspace modules ───────────────────────────────────── */
    struct limine_file *m;

    /* 0: hello (Linux ELF smoke-test) */
    if ((m = get_module(0))) linux_exec(m->address, (size_t)m->size);
    /* 1: wintest.exe (Windows PE) */
    if ((m = get_module(1))) windows_exec(m->address, (size_t)m->size);
    /* 2: mactest (Mach-O) */
    if ((m = get_module(2))) macos_exec(m->address, (size_t)m->size);
    /* drm_test: DRM/KMS + virgl smoke test (see docs/drivers/graphics.md) */
    if ((m = module_find("drm_test"))) linux_exec(m->address, (size_t)m->size);
    /* 5: terminal — registered for on-demand launch, not auto-started */
    if ((m = get_module(5))) {
        exec_register("terminal", m->address, (uint64_t)m->size);
    }

    /* ── Store compositor+wizard modules for post-splash launch ─────── */
    if ((m = get_module(3))) { g_comp_addr  = m->address; g_comp_size  = (size_t)m->size; }
    if ((m = get_module(4))) { g_setup_addr = m->address; g_setup_size = (size_t)m->size; }
    boot_flow_set_post_splash(post_splash_launch);

    /* ── Boot splash thread ─────────────────────────────────────────── */
    kernel_thread_start(boot_flow_run);
    kernel_thread_start(kernel_services_thread);

    sched_idle();
}
