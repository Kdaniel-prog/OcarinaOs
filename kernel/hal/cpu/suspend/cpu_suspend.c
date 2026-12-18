/* kernel/hal/cpu/suspend/cpu_suspend.c — Linux x86_acpi_suspend_lowlevel and wakeup_64.S for the bootstrap CPU (see docs/drivers/sleep.md). */
#include "cpu_suspend.h"
#include "hal/cpu/cpu.h"
#include "cpu_state.h"
#include "hal/cpu/msr.h"
#include "hal/cpu/smp/real_mode_trampoline.h"

#define ENOMEM          12
#define FPU_STATE_BYTES 512   /* FXSAVE area */

/* Field order matches the offsets in kernel/arch/x86_64/suspend_context.asm. */
typedef struct {
    uint64_t rbx, rbp, r12, r13, r14, r15;
    uint64_t stack_pointer;
    uint64_t return_address;
    uint64_t page_map;
} cpu_suspend_context_t;

int  cpu_suspend_save(cpu_suspend_context_t *context) __attribute__((returns_twice));
void cpu_suspend_resume_entry(cpu_suspend_context_t *context);

static cpu_suspend_context_t context;
static cpu_control_state_t   control_state;
static uint8_t               fpu_state[FPU_STATE_BYTES] __attribute__((aligned(16)));
static uint64_t              user_fs_base, user_gs_base;   /* the calling thread's; KERNEL_GS_BASE holds the user one in the kernel */

int cpu_suspend(int (*enter)(uint64_t waking_vector)) {
    __asm__ volatile("fxsave (%0)" :: "r"(fpu_state) : "memory");   /* the user state of the thread that asked for sleep */
    cpu_control_state_save(&control_state);
    user_fs_base = msr_read(MSR_FS_BASE);
    user_gs_base = msr_read(MSR_KERNEL_GS_BASE);
    if (!cpu_suspend_save(&context)) {
        real_mode_trampoline_target_t target = {
            .entry = (uint64_t)cpu_suspend_resume_entry, .stack_top = context.stack_pointer, .argument = (uint64_t)&context,
        };
        uint64_t waking_vector = real_mode_trampoline_prepare(&target);
        int result = waking_vector ? enter(waking_vector) : -ENOMEM;
        if (result < 0) return result;   /* never slept: nothing was lost */
    }
    cpu_control_state_restore(&control_state);
    cpu_resume_current(0);
    msr_write(MSR_FS_BASE, user_fs_base);
    msr_write(MSR_KERNEL_GS_BASE, user_gs_base);
    __asm__ volatile("fxrstor (%0)" :: "r"(fpu_state) : "memory");
    return 0;
}
