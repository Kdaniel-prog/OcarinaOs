#include "gdt.h"
#include "smp.h"
#include "platform/serial.h"
#include "../../kernel/mm/kernel_stack.h"
#include <stdint.h>

// ── 8-byte GDT entry ──────────────────────────────────────────────────────────

typedef struct __attribute__((packed)) {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid1;
    uint8_t  access;       // P DPL[1:0] S Type[3:0]
    uint8_t  gran;         // G D/B L AVL Limit[19:16]
    uint8_t  base_mid2;
} gdt_entry_t;

// ── 16-byte TSS descriptor (64-bit System Descriptor) ─────────────────────────

typedef struct __attribute__((packed)) {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid1;
    uint8_t  access;       // 0x89 = P=1 DPL=0 S=0 Type=9 (TSS available)
    uint8_t  gran;
    uint8_t  base_mid2;
    uint32_t base_high;
    uint32_t reserved;
} tss_desc_t;

// ── 64-bit TSS ────────────────────────────────────────────────────────────────

typedef struct __attribute__((packed)) {
    uint32_t reserved0;
    uint64_t rsp0;         // kernel RSP used on ring-3 → ring-0 transitions
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];       // interrupt stack table; ist[n - 1] is IST slot n
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb;         // offset past end of TSS = no IOPB
} tss64_t;

// ── Full GDT table ────────────────────────────────────────────────────────────
// Layout (offsets match the #defines in gdt.h):
//   0x00  null
//   0x08  kernel CS  (64-bit, ring 0, code)
//   0x10  kernel SS  (ring 0, data)
//   0x18  user   SS  (ring 3, data)   ← must be before user CS for SYSRETQ
//   0x20  user   CS  (64-bit, ring 3, code)
//   0x28  TSS descriptor (16 bytes)

typedef struct __attribute__((packed)) {
    gdt_entry_t null;
    gdt_entry_t kernel_cs;
    gdt_entry_t kernel_ss;
    gdt_entry_t user_ss;
    gdt_entry_t user_cs;
    tss_desc_t  tss;
} gdt_table_t;

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} gdtr_t;

#define BOOTSTRAP_CPU_INDEX 0

static gdt_table_t gdt_tables[SMP_MAXIMUM_CPUS];
static tss64_t     task_state_segments[SMP_MAXIMUM_CPUS];

// ── Helpers ───────────────────────────────────────────────────────────────────

static gdt_entry_t make_entry(uint8_t access, uint8_t gran) {
    return (gdt_entry_t){
        .limit_low = 0xFFFF,
        .base_low  = 0, .base_mid1 = 0, .base_mid2 = 0,
        .access    = access,
        .gran      = gran,
    };
}

// ── Public API ────────────────────────────────────────────────────────────────

void gdt_set_tss_rsp0(uint32_t cpu_index, uint64_t rsp0) {
    task_state_segments[cpu_index].rsp0 = rsp0;
}

void gdt_initialize_cpu(uint32_t cpu_index) {
    gdt_table_t *gdt = &gdt_tables[cpu_index];
    tss64_t *tss = &task_state_segments[cpu_index];
    gdtr_t gdtr;
    gdt->null      = (gdt_entry_t){0};

    // access=0x9A: P=1 DPL=0 S=1 Type=1010 (code, exec/read)
    // gran=0xAF:   G=1 D=0 L=1 (64-bit) limit[19:16]=0xF
    gdt->kernel_cs = make_entry(0x9A, 0xAF);

    // access=0x92: P=1 DPL=0 S=1 Type=0010 (data, read/write)
    // gran=0xCF:   G=1 D=1 limit[19:16]=0xF
    gdt->kernel_ss = make_entry(0x92, 0xCF);

    // access=0xF2: P=1 DPL=3 S=1 Type=0010 (data, ring 3)
    gdt->user_ss   = make_entry(0xF2, 0xCF);

    // access=0xFA: P=1 DPL=3 S=1 Type=1010 (code, ring 3, 64-bit)
    gdt->user_cs   = make_entry(0xFA, 0xAF);

    // TSS descriptor
    tss->iopb = sizeof(tss64_t);   // no IOPB beyond the TSS itself
    for (int slot = 0; slot < GDT_IST_STACK_COUNT; slot++) {
        if (!tss->ist[slot]) tss->ist[slot] = (uint64_t)kernel_stack_allocate();
        if (!tss->ist[slot]) { serial_puts("[GDT] FATAL: no memory for interrupt stacks\n"); for (;;) __asm__ volatile ("hlt"); }
    }
    uint64_t tss_base  = (uint64_t)tss;
    uint16_t tss_limit = (uint16_t)(sizeof(tss64_t) - 1);
    gdt->tss = (tss_desc_t){
        .limit_low  = tss_limit,
        .base_low   = (uint16_t)(tss_base        & 0xFFFF),
        .base_mid1  = (uint8_t)((tss_base >> 16) & 0xFF),
        .access     = 0x89,   // P=1 DPL=0 S=0 Type=9 (64-bit TSS, available)
        .gran       = 0x00,
        .base_mid2  = (uint8_t)((tss_base >> 24) & 0xFF),
        .base_high  = (uint32_t)(tss_base >> 32),
        .reserved   = 0,
    };

    gdtr.limit = sizeof(gdt_table_t) - 1;
    gdtr.base  = (uint64_t)gdt;

    __asm__ volatile (
        "lgdt %0\n\t"
        // Reload CS via a far return (lretq pops RIP then CS)
        "pushq $0x08\n\t"
        "lea 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        // Reload data segment registers
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "xor %%ax, %%ax\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        :: "m"(gdtr) : "rax", "memory"
    );

    // Load TSS selector
    __asm__ volatile ("ltr %0" :: "r"((uint16_t)GDT_TSS));

    if (cpu_index == BOOTSTRAP_CPU_INDEX) serial_puts("[GDT] Initialized with user-space segments and TSS.\n");
}
