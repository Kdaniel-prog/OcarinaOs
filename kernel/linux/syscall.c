#include "syscall.h"
#include "../../hal/serial.h"
#include "../../hal/gdt.h"
#include "../../hal/per_cpu.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/macos/mach_syscall.h"
#include <stdint.h>
#include <stddef.h>

// ── Per-CPU data (accessed by hal/syscall.asm via GS segment) ─────────────────
per_cpu_t per_cpu_data = { .user_rsp = 0, .kernel_rsp = 0 };

// ── MSR addresses ─────────────────────────────────────────────────────────────
#define MSR_EFER            0xC0000080  // Extended Feature Enable Register
#define MSR_STAR            0xC0000081  // Syscall target selectors
#define MSR_LSTAR           0xC0000082  // 64-bit syscall RIP (our entry point)
#define MSR_FMASK           0xC0000084  // RFLAGS mask applied on SYSCALL
#define MSR_FS_BASE         0xC0000100  // FS segment base (user TLS)
#define MSR_GS_BASE         0xC0000101  // GS segment base (current)
#define MSR_KERNEL_GS_BASE  0xC0000102  // GS base swapped in by SWAPGS

#define EFER_SCE  (1ULL << 0)   // SYSCALL Enable

// ── MSR helpers ───────────────────────────────────────────────────────────────

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t lo = (uint32_t)val;
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile ("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
}

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

// ── Syscall table ─────────────────────────────────────────────────────────────

#define SYSCALL_MAX 512

typedef int64_t (*syscall_fn_t)(uint64_t, uint64_t, uint64_t,
                                uint64_t, uint64_t, uint64_t);

static syscall_fn_t syscall_table[SYSCALL_MAX];

// Declared in syscalls.c – one registration function per syscall group
extern void linux_register_syscalls(syscall_fn_t *table, int max);

// ── Dispatch ──────────────────────────────────────────────────────────────────

int64_t syscall_dispatch(uint64_t nr,
                         uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6) {
    // Route to the correct personality's syscall handler.
    thread_t *t = sched_current();
    if (t && t->process) {
        if (t->process->personality == PERSONALITY_WINDOWS)
            return nt_dispatch(nr, a1, a2, a3, a4, a5, a6);
        if (t->process->personality == PERSONALITY_MACOS)
            return mach_dispatch(nr, a1, a2, a3, a4, a5, a6);
    }

    // Default: Linux personality
    if (nr >= SYSCALL_MAX || !syscall_table[nr]) {
        return -38;  // -ENOSYS
    }
    return syscall_table[nr](a1, a2, a3, a4, a5, a6);
}

// ── Init ──────────────────────────────────────────────────────────────────────

extern void syscall_entry(void);   // defined in hal/syscall.asm

void linux_syscall_init(void) {
    // Enable SYSCALL/SYSRET (SCE) and No-Execute page protection (NXE) in EFER
    uint64_t efer = rdmsr(MSR_EFER);
    wrmsr(MSR_EFER, efer | EFER_SCE | (1ULL << 11) /* NXE */);

    // STAR[47:32] = kernel CS selector (used on SYSCALL entry)
    // STAR[63:48] = base for SYSRETQ selectors:
    //   user CS = STAR[63:48]+16 | 3 = 0x10+0x10|3 = 0x23 → GDT[4] (GDT_USER_CS)
    //   user SS = STAR[63:48]+8  | 3 = 0x10+0x08|3 = 0x1B → GDT[3] (GDT_USER_SS)
    uint64_t star = ((uint64_t)GDT_KERNEL_CS << 32) |
                    ((uint64_t)GDT_KERNEL_SS << 48);
    wrmsr(MSR_STAR, star);

    // LSTAR = our SYSCALL entry point
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);

    // FMASK: clear IF (interrupts), DF, and TF on SYSCALL entry
    wrmsr(MSR_FMASK, (1 << 9) | (1 << 10) | (1 << 8));

    // GS base setup for swapgs protocol:
    //   Kernel mode (now):  GS.base        = &per_cpu_data  (direct access via gs:0/gs:8)
    //                       KERNEL_GS_BASE = 0              (user's initial GS = 0)
    //   On linux_enter_userspace → swapgs:
    //                       GS.base        = 0              (user sees no kernel data)
    //                       KERNEL_GS_BASE = &per_cpu_data  (ready for next SYSCALL entry)
    //   On SYSCALL entry → swapgs:
    //                       GS.base        = &per_cpu_data  ✓
    //                       KERNEL_GS_BASE = 0 (or user TLS after arch_prctl)
    wrmsr(MSR_GS_BASE,        (uint64_t)&per_cpu_data);
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    // Register all Linux syscall implementations
    linux_register_syscalls(syscall_table, SYSCALL_MAX);

    serial_puts("[SYSCALL] Linux syscall interface initialized.\n");
}
