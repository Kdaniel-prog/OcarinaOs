#include "syscall.h"
#include "task.h"
#include "platform/serial.h"
#include "cpu/gdt.h"
#include "cpu/per_cpu.h"
#include "cpu/msr.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/macos/mach_syscall.h"
#include <stddef.h>

/* Per-CPU data read by hal/cpu/syscall.asm through GS. */
per_cpu_t per_cpu_data = { .user_rsp = 0, .kernel_rsp = 0 };

#define EFER_SYSCALL_ENABLE (1ULL << 0)
#define EFER_NO_EXECUTE     (1ULL << 11)
#define RFLAGS_TRAP         (1ULL << 8)
#define RFLAGS_INTERRUPT    (1ULL << 9)
#define RFLAGS_DIRECTION    (1ULL << 10)

static syscall_fn_t syscall_table[SYSCALL_MAX];

void syscall_handle(trap_frame_t *frame) {
    uint64_t number = frame->vector;
    process_t *process = sched_current()->process;
    if (process->personality == PERSONALITY_WINDOWS) {
        frame->rax = (uint64_t)nt_dispatch(number, frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9);
        return;
    }
    if (process->personality == PERSONALITY_MACOS) {
        frame->rax = (uint64_t)mach_dispatch(number, frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9);
        return;
    }
    int64_t result = -ENOSYS;
    if (number < SYSCALL_MAX && syscall_table[number])
        result = syscall_table[number](frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9);
    frame->rax = (uint64_t)result;
    linux_return_to_user(frame);
}

void linux_syscall_init(void) {
    msr_write(MSR_EFER, msr_read(MSR_EFER) | EFER_SYSCALL_ENABLE | EFER_NO_EXECUTE);
    /* STAR: kernel CS/SS on entry; SYSRET would use user SS = base+8, CS = base+16 (we return with IRETQ). */
    msr_write(MSR_STAR, ((uint64_t)GDT_KERNEL_CS << 32) | ((uint64_t)GDT_KERNEL_SS << 48));
    msr_write(MSR_LSTAR, (uint64_t)syscall_entry);
    msr_write(MSR_FMASK, RFLAGS_TRAP | RFLAGS_INTERRUPT | RFLAGS_DIRECTION);
    /* swapgs protocol: kernel GS.base = &per_cpu_data while in the kernel, 0 in user mode. */
    msr_write(MSR_GS_BASE, (uint64_t)&per_cpu_data);
    msr_write(MSR_KERNEL_GS_BASE, 0);

    linux_register_file_syscalls(syscall_table);
    linux_register_process_syscalls(syscall_table);
    linux_register_signal_syscalls(syscall_table);
    linux_register_memory_syscalls(syscall_table);
    linux_register_futex_syscalls(syscall_table);
    linux_register_time_syscalls(syscall_table);
    linux_register_poll_syscalls(syscall_table);
    linux_register_socket_syscalls(syscall_table);
    linux_register_event_syscalls(syscall_table);
    linux_register_system_syscalls(syscall_table);
    linux_signal_initialize();
    linux_time_initialize();

    serial_puts("[SYSCALL] Linux syscall interface initialized.\n");
}
