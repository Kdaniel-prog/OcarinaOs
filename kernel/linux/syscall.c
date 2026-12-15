#include "syscall.h"
#include "task.h"
#include "file_permissions.h"
#include "platform/serial.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/windows/nt_syscall.h"
#include "../../kernel/macos/mach_syscall.h"
#include <stddef.h>

static syscall_fn_t syscall_table[SYSCALL_MAX];

void syscall_handle(trap_frame_t *frame) {
    personality_t personality = sched_current()->process->personality;
    if (personality == PERSONALITY_WINDOWS || personality == PERSONALITY_MACOS) {
        if (personality == PERSONALITY_WINDOWS) nt_dispatch(frame);
        else mach_dispatch(frame);
        // NT and Mach have no signals: a register state IRETQ cannot return to ends the process (SEC-1).
        if (!user_register_state_valid(frame)) process_exit_current(PROCESS_EXIT_STATUS_FAULT);
        return;
    }
    accounting_kernel_enter(linux_current_thread());
    uint64_t number = frame->vector;
    int64_t result = -ENOSYS;
    if (number < SYSCALL_MAX && syscall_table[number])
        result = syscall_table[number](frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9);
    frame->rax = (uint64_t)result;
    linux_return_from_syscall(frame);
}

int64_t linux_syscall_invoke(uint64_t number, const uint64_t arguments[6]) {
    return syscall_table[number](arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5]);
}

/* The syscall MSRs are set per CPU by cpu_initialize_current (hal/cpu/cpu.c). */
void linux_syscall_init(void) {
    linux_file_permissions_initialize();
    linux_register_file_syscalls(syscall_table);
    linux_register_process_syscalls(syscall_table);
    linux_register_signal_syscalls(syscall_table);
    linux_register_memory_syscalls(syscall_table);
    linux_register_futex_syscalls(syscall_table);
    linux_register_time_syscalls(syscall_table);
    linux_register_poll_syscalls(syscall_table);
    linux_register_socket_syscalls(syscall_table);
    linux_register_event_syscalls(syscall_table);
    linux_register_filesystem_syscalls(syscall_table);
    linux_register_system_syscalls(syscall_table);
    linux_register_reboot_syscalls(syscall_table);
    linux_register_scheduler_syscalls(syscall_table);
    linux_register_log_syscalls(syscall_table);
    linux_register_io_uring_syscalls(syscall_table);
    linux_register_credential_syscalls(syscall_table);
    linux_register_inotify_syscalls(syscall_table);
    linux_register_namespace_syscalls(syscall_table);
    linux_signal_initialize();

    serial_puts("[SYSCALL] Linux syscall interface initialized.\n");
}
