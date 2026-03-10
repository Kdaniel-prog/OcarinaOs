#include <stdint.h>
#include <stddef.h>
#include "../../hal/serial.h"
#include "../../hal/limine_requests.h"
#include "../../hal/idt.h"
#include "../../hal/pit.h"
#include "../../hal/gdt.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/linux/syscall.h"
#include "../../kernel/linux/elf_loader.h"
#include "../../kernel/linux/fd.h"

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
    serial_puts("[OcarinaOs] Kernel booted.\n");

    if (limine_memmap_request.response == NULL) {
        serial_puts("[PMM] FATAL: No memory map from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    pmm_init(limine_memmap_request.response);
    serial_puts("[PMM] Physical memory manager initialized.\n");

    if (limine_hhdm_request.response == NULL) {
        serial_puts("[VMM] FATAL: No HHDM from bootloader!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    vmm_init(limine_hhdm_request.response->offset);

    // GDT must come before syscall init (SYSRET needs user-space segments)
    gdt_init();

    idt_init();
    idt_set_gate(32, irq0_handler, 0x8E);
    pit_init(100);
    sched_init();

    linux_syscall_init();

    serial_puts("[OcarinaOs] All subsystems initialized.\n");
    serial_puts("[OcarinaOs] Phase 3: Linux personality active.\n");

    // Load the first Limine module as a Linux ELF
    if (limine_module_request.response != NULL &&
        limine_module_request.response->module_count > 0) {
        struct limine_file *mod = limine_module_request.response->modules[0];
        serial_puts("[OcarinaOs] Module: ");
        serial_puts(mod->path);
        serial_puts("\n");
        linux_exec(mod->address, (size_t)mod->size);
    } else {
        serial_puts("[OcarinaOs] No module – running idle.\n");
    }

    __asm__ volatile ("sti");
    sched_yield();              // hand off to the first queued Linux thread
    for (;;) __asm__ volatile ("hlt");
}
