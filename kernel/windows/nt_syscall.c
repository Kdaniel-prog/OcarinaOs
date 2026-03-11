#include "nt_syscall.h"
#include "../../hal/serial.h"
#include <stdint.h>
#include <stddef.h>

// ── NT NTSTATUS codes ─────────────────────────────────────────────────────────
#define STATUS_SUCCESS          ((int64_t)0x00000000)
#define STATUS_NOT_IMPLEMENTED  ((int64_t)(int32_t)0xC0000002)
#define STATUS_INVALID_HANDLE   ((int64_t)(int32_t)0xC0000008)

// ── NT syscall table ──────────────────────────────────────────────────────────
// Windows 10 (build 19041 / 21H1) syscall numbers are used.
// Only a small subset is implemented; all others return STATUS_NOT_IMPLEMENTED.

#define NT_SYSCALL_MAX 512

typedef int64_t (*nt_fn_t)(uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t);

static nt_fn_t nt_table[NT_SYSCALL_MAX];

// Declared in nt_syscalls.c
extern void nt_register_syscalls(nt_fn_t *table, int max);

// ── Dispatch ──────────────────────────────────────────────────────────────────

int64_t nt_dispatch(uint64_t nr,
                    uint64_t a1, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5, uint64_t a6) {
    // Remap Linux-order args to NT calling convention.
    // hal/syscall.asm rearranges registers so syscall_dispatch receives:
    //   a1=orig_rdi, a2=orig_rsi, a3=orig_rdx, a4=orig_r10, a5=orig_r8, a6=orig_r9
    // NT userspace sets:  r10=arg1, rdx=arg2, r8=arg3, r9=arg4
    // Therefore:          NT_a1=a4, NT_a2=a3, NT_a3=a5, NT_a4=a6
    (void)a1; (void)a2;     // orig_rdi/rsi not used in NT calling convention
    uint64_t nt_a1 = a4;   // r10 → first NT argument
    uint64_t nt_a2 = a3;   // rdx → second NT argument
    uint64_t nt_a3 = a5;   // r8  → third NT argument
    uint64_t nt_a4 = a6;   // r9  → fourth NT argument

    if (nr >= NT_SYSCALL_MAX || !nt_table[nr]) {
        serial_puts("[NT] Unknown syscall nr=");
        // Simple decimal print (syscall numbers are small)
        char buf[8]; int pos = 7; buf[7] = '\0';
        uint64_t v = nr;
        do { pos--; buf[pos] = '0' + (v % 10); v /= 10; } while (v && pos > 0);
        serial_puts(buf + pos);
        serial_puts("\n");
        return STATUS_NOT_IMPLEMENTED;
    }

    return nt_table[nr](nt_a1, nt_a2, nt_a3, nt_a4, 0, 0);
}

// ── Init ──────────────────────────────────────────────────────────────────────

void nt_syscall_init(void) {
    for (int i = 0; i < NT_SYSCALL_MAX; i++) nt_table[i] = NULL;
    nt_register_syscalls(nt_table, NT_SYSCALL_MAX);
    serial_puts("[NT] NT syscall table initialized.\n");
}
