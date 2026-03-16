#include <stdint.h>
#include <stddef.h>
#include "platform/serial.h"
#include "display/fb.h"
#include "platform/limine_requests.h"
#include "cpu/idt.h"
#include "platform/pit.h"
#include "cpu/gdt.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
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
#include "input/kbd.h"
#include "display/gfx.h"
#include "input/mouse.h"
#include "display/bga.h"
#include "display/virtio_gpu.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/wm/wm.h"
#include "../../kernel/shell/kshell.h"
#include "../../kernel/boot/boot_flow.h"
#include "../../kernel/gui/compositor.h"
#include "ui_scale.h"

volatile uint64_t tick_count = 0;

extern void irq0_handler(void);
extern void linux_enter_userspace(uint64_t rip, uint64_t rsp, uint64_t rflags);

// Print a 64-bit value as 16 hex digits to the serial port.
static void serial_hex64(uint64_t val) {
    static const char h[] = "0123456789ABCDEF";
    char buf[17];
    buf[16] = '\0';
    for (int i = 15; i >= 0; i--) { buf[i] = h[val & 0xF]; val >>= 4; }
    serial_puts(buf);
}

// ── User stack ────────────────────────────────────────────────────────────────
// 8 pages (32 KB) mapped just below the canonical user address-space ceiling.
#define USER_STACK_PAGES 8ULL
#define USER_STACK_TOP   0x00007FFFFFFFF000ULL
#define USER_STACK_BASE  (USER_STACK_TOP - USER_STACK_PAGES * 4096ULL)

// ── Kernel trampoline ─────────────────────────────────────────────────────────
// Entered the first time the scheduler picks a Linux user thread.
// Switches pagemap, then jumps to ring 3 via iretq (does not return).
static void linux_userspace_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;

    vmm_switch_pagemap(proc->pagemap);

    uint64_t rip = t->user_rip;
    uint64_t rsp = t->user_rsp;
    t->user_rip  = 0;
    t->user_rsp  = 0;

    serial_puts("[EXEC] Entering userspace: rip=0x");
    serial_hex64(rip);
    serial_puts(" rsp=0x");
    serial_hex64(rsp);
    serial_puts("\n");

    linux_enter_userspace(rip, rsp, 0x202);   // IF=1, reserved=1
}

// ── Windows userspace trampoline ──────────────────────────────────────────────
// Mirrors linux_userspace_trampoline – switches pagemap, then enters ring 3.
// The same linux_enter_userspace (IRETQ) works for any personality.
static void windows_userspace_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;

    vmm_switch_pagemap(proc->pagemap);

    uint64_t rip = t->user_rip;
    uint64_t rsp = t->user_rsp;
    t->user_rip  = 0;
    t->user_rsp  = 0;

    serial_puts("[PE] Entering Windows userspace: rip=0x");
    serial_hex64(rip);
    serial_puts(" rsp=0x");
    serial_hex64(rsp);
    serial_puts("\n");

    linux_enter_userspace(rip, rsp, 0x202);   // IF=1, reserved=1
}

// ── Launch a Windows PE binary loaded by Limine ──────────────────────────────
static void windows_exec(const void *pe_data, size_t pe_size) {
    process_t *proc = process_create(PERSONALITY_WINDOWS);
    if (!proc) { serial_puts("[PE] process_create failed.\n"); return; }

    pe_load_result_t res;
    if (pe_load(pe_data, pe_size, proc->pagemap, &res) != 0) {
        serial_puts("[PE] PE load failed.\n");
        return;
    }
    serial_puts("[PE] Loaded: entry=0x");
    serial_hex64(res.entry);
    serial_puts(" base=0x");
    serial_hex64(res.image_base);
    serial_puts("\n");

    // Map user stack (same VA as Linux – each process has its own pagemap)
    for (uint64_t i = 0; i < USER_STACK_PAGES; i++) {
        void *phys = pmm_alloc();
        if (!phys) { serial_puts("[PE] OOM for user stack.\n"); return; }
        uint64_t virt = USER_STACK_BASE + i * 4096ULL;
        vmm_map_page(proc->pagemap, virt, (uint64_t)phys,
                     VMM_USER | VMM_WRITABLE | VMM_NX);
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }

    // Initialize Windows personality data
    proc->pdata.windows.handle_table = handle_table_create();
    proc->pdata.windows.token        = NULL;
    proc->pdata.windows.image_base   = res.image_base;
    proc->pdata.windows.exit_status  = 0;

    // Create the main thread
    thread_t *t = thread_create(proc, windows_userspace_trampoline);
    if (!t) { serial_puts("[PE] thread_create failed.\n"); return; }

    t->user_rip = res.entry;
    t->user_rsp = USER_STACK_TOP - 16ULL;   // 16-byte aligned

    sched_add_thread(t);
    serial_puts("[PE] Windows process queued.\n");
}

// ── macOS userspace trampoline ────────────────────────────────────────────────
static void macos_userspace_trampoline(void) {
    thread_t  *t    = sched_current();
    process_t *proc = t->process;

    vmm_switch_pagemap(proc->pagemap);

    uint64_t rip = t->user_rip;
    uint64_t rsp = t->user_rsp;
    t->user_rip  = 0;
    t->user_rsp  = 0;

    serial_puts("[Mach] Entering macOS userspace: rip=0x");
    serial_hex64(rip);
    serial_puts(" rsp=0x");
    serial_hex64(rsp);
    serial_puts("\n");

    linux_enter_userspace(rip, rsp, 0x202);
}

// ── Launch a Mach-O binary loaded by Limine ───────────────────────────────────
static void macos_exec(const void *data, size_t size) {
    process_t *proc = process_create(PERSONALITY_MACOS);
    if (!proc) { serial_puts("[Mach] process_create failed.\n"); return; }

    macho_load_result_t res;
    if (macho_load(data, size, proc->pagemap, &res) != 0) {
        serial_puts("[Mach] Mach-O load failed.\n");
        return;
    }

    // Map user stack at the same canonical address; each process has its own pagemap.
    for (uint64_t i = 0; i < USER_STACK_PAGES; i++) {
        void *phys = pmm_alloc();
        if (!phys) { serial_puts("[Mach] OOM for user stack.\n"); return; }
        uint64_t virt = USER_STACK_BASE + i * 4096ULL;
        vmm_map_page(proc->pagemap, virt, (uint64_t)phys,
                     VMM_USER | VMM_WRITABLE | VMM_NX);
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }

    proc->pdata.macos.mmap_next = 0x7F0000000000ULL;
    proc->pdata.macos.fdt       = fd_table_create();

    thread_t *t = thread_create(proc, macos_userspace_trampoline);
    if (!t) { serial_puts("[Mach] thread_create failed.\n"); return; }

    t->user_rip = res.entry;
    t->user_rsp = USER_STACK_TOP - 16ULL;

    sched_add_thread(t);
    serial_puts("[Mach] macOS process queued.\n");
}

// ── Launch a Linux ELF binary loaded by Limine ───────────────────────────────
static void linux_exec(const void *elf_data, size_t elf_size) {
    process_t *proc = process_create(PERSONALITY_LINUX);
    if (!proc) { serial_puts("[EXEC] process_create failed.\n"); return; }

    elf_load_result_t res;
    if (elf_load(elf_data, elf_size, proc->pagemap, &res) != 0) {
        serial_puts("[EXEC] ELF load failed.\n");
        return;
    }
    serial_puts("[EXEC] ELF loaded: entry=0x");
    serial_hex64(res.entry);
    serial_puts(" brk=0x");
    serial_hex64(res.brk_start);
    serial_puts("\n");

    // Map user stack (zeroed via HHDM)
    for (uint64_t i = 0; i < USER_STACK_PAGES; i++) {
        void *phys = pmm_alloc();
        if (!phys) { serial_puts("[EXEC] OOM for user stack.\n"); return; }
        uint64_t virt = USER_STACK_BASE + i * 4096ULL;
        vmm_map_page(proc->pagemap, virt, (uint64_t)phys,
                     VMM_USER | VMM_WRITABLE | VMM_NX);
        uint64_t *kv = phys_to_virt((uint64_t)phys);
        for (int j = 0; j < 512; j++) kv[j] = 0;
    }

    // Initialize Linux personality data
    proc->pdata.linux.uid         = 1000;
    proc->pdata.linux.gid         = 1000;
    proc->pdata.linux.signal_mask = 0;
    proc->pdata.linux.brk_start   = res.brk_start;
    proc->pdata.linux.brk_current = res.brk_start;
    proc->pdata.linux.mmap_next   = 0x7F0000000000ULL;
    proc->pdata.linux.fdt         = fd_table_create();

    // Create the main thread – it starts in linux_userspace_trampoline
    thread_t *t = thread_create(proc, linux_userspace_trampoline);
    if (!t) { serial_puts("[EXEC] thread_create failed.\n"); return; }

    // Store ring-3 entry info for the trampoline
    t->user_rip = res.entry;
    t->user_rsp = USER_STACK_TOP - 16ULL;   // 16-byte aligned, below top

    sched_add_thread(t);
    serial_puts("[EXEC] Linux process queued.\n");
}

// ── Kernel entry point ────────────────────────────────────────────────────────

void kmain(void) {
    serial_init();

    /* Suppress fb text console during boot – all kernel messages go to serial
     * only.  The boot_flow thread draws its own graphical splash screen. */
    fb_set_silent(1);

    /* ── Framebuffer + GPU init ─────────────────────────────────────────── */
    if (limine_fb_request.response &&
        limine_fb_request.response->framebuffer_count > 0) {
        struct limine_framebuffer *fb =
            limine_fb_request.response->framebuffers[0];

        /* Phase 17: BGA — set resolution via SCREEN_W×SCREEN_H (Makefile vars).
         * Defaults to 1280×720.  Pass e.g. make run SCREEN_W=1920 SCREEN_H=1080
         * Works with QEMU -vga std (default) and VirtualBox.
         * The framebuffer physical address (BAR0) stays the same. */
        int fb_w = (int)fb->width, fb_h = (int)fb->height;
        if (bga_try_set_mode(SCREEN_W, SCREEN_H)) {
            fb_w = SCREEN_W; fb_h = SCREEN_H;
            serial_puts("[BGA] Resolution set via Makefile SCREEN_W/SCREEN_H.\n");
        } else {
            serial_puts("[BGA] Not found — keeping Limine resolution.\n");
        }
        fb_init(fb->address, (uint64_t)fb_w, (uint64_t)fb_h,
                (uint64_t)fb_w * 4, fb->bpp);
        ui_scale_init(fb_w, fb_h);
    }

    serial_puts("[OcarinaOs] Kernel booted.\n");

    if (limine_memmap_request.response == NULL) {
        serial_puts("[PMM] FATAL: No memory map from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    if (limine_hhdm_request.response == NULL) {
        serial_puts("[VMM] FATAL: No HHDM from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    /* Pass HHDM offset to PMM so the bitmap lives at a HHDM virtual address,
     * accessible from any pagemap (kernel-thread pagemaps lack identity map). */
    pmm_init(limine_memmap_request.response, limine_hhdm_request.response->offset);
    serial_puts("[PMM] Physical memory manager initialized.\n");

    vmm_init(limine_hhdm_request.response->offset);

    // GDT must come before syscall init (SYSRET needs user-space segments)
    gdt_init();

    idt_init();
    idt_set_gate(32, irq0_handler, 0x8E);
    pit_init(100);
    heap_init();

    /* Phase 19: VirtIO-GPU — GPU-backed display in QEMU.
     * Requires: -machine q35 -vga none -device virtio-gpu-pci (UEFI boot).
     * Falls back gracefully if the device is not present. */
    virtio_gpu_init();

    /* Compositor: initialise screen geometry + backbuffer BEFORE mouse_init()
     * so gfx_set_backbuf() is registered before the first cursor draw. */
    compositor_init();
    compositor_set_fps_cap(60);

    kbd_init();

    /* mouse_init() draws the SW cursor at screen centre via gfx_cursor_init().
     * Initialise HW cursor AFTER so we can sync it to that position immediately. */
    mouse_init();

    /* Unmask IRQ12 now that SW cursor is ready — no HW cursor delay needed. */
    mouse_irq_enable();

    mouse_set_button_handler(wm_handle_click);
    mouse_set_move_handler(wm_handle_move);
    wm_init();
    sched_init();

    linux_syscall_init();
    nt_syscall_init();

    // ── VFS / filesystem layer ─────────────────────────────────────
    ramfs_init();
    vfs_init();
    vfs_mount("/", ramfs_root());

    // /dev directory + devices
    vnode_t *dev_dir  = ramfs_mkdir(ramfs_root(), "dev");
    devfs_init(dev_dir);

    // /proc directory + files
    vnode_t *proc_dir = ramfs_mkdir(ramfs_root(), "proc");
    procfs_init(proc_dir);

    ipc_bridge_init();
    mach_syscall_init();

    serial_puts("[OcarinaOs] All subsystems initialized.\n");
    serial_puts("[OcarinaOs] Phase 7b: Linux + Windows + macOS + interactive kshell active.\n");

    // Module 0: Linux ELF (hello)
    // Module 1: Windows PE (wintest.exe)
    if (limine_module_request.response != NULL &&
        limine_module_request.response->module_count > 0) {
        struct limine_file *mod0 = limine_module_request.response->modules[0];
        serial_puts("[OcarinaOs] Linux module: ");
        serial_puts(mod0->path);
        serial_puts("\n");
        linux_exec(mod0->address, (size_t)mod0->size);
    } else {
        serial_puts("[OcarinaOs] No Linux module – running idle.\n");
    }

    if (limine_module_request.response != NULL &&
        limine_module_request.response->module_count > 1) {
        struct limine_file *mod1 = limine_module_request.response->modules[1];
        serial_puts("[OcarinaOs] Windows module: ");
        serial_puts(mod1->path);
        serial_puts("\n");
        windows_exec(mod1->address, (size_t)mod1->size);
    } else {
        serial_puts("[OcarinaOs] No Windows module.\n");
    }

    if (limine_module_request.response != NULL &&
        limine_module_request.response->module_count > 2) {
        struct limine_file *mod2 = limine_module_request.response->modules[2];
        serial_puts("[OcarinaOs] macOS module: ");
        serial_puts(mod2->path);
        serial_puts("\n");
        macos_exec(mod2->address, (size_t)mod2->size);
    } else {
        serial_puts("[OcarinaOs] No macOS module.\n");
    }

    /* ── Boot flow thread: splash → desktop → terminal → kshell ─────── */
    process_t *boot_proc = process_create(PERSONALITY_KERNEL);
    if (boot_proc) {
        thread_t *boot_t = thread_create(boot_proc, boot_flow_run);
        if (boot_t) sched_add_thread(boot_t);
    }

    __asm__ volatile ("sti");
    sched_yield();
    for (;;) __asm__ volatile ("hlt");
}