/* kernel/core/panic/panic.c — kernel panics and fatal user faults (see docs/kernel/logging.md). */
#include "panic.h"
#include "kernel_symbols.h"
#include "core/boot_parameters.h"
#include "core/log/log.h"
#include "lib/text/format.h"
#include "hal/cpu/smp/smp.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/interrupts/machine_check.h"
#include "drivers/gpu/framebuffer/fb.h"
#include "power/system_power.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "vfs/pstore/pstore.h"
#include "sched/process.h"
#include <stdarg.h>

#define PANIC_NO_CPU             0xFFFFFFFFu
#define PANIC_LINE_SIZE          256
#define PANIC_REASON_SIZE        128
#define BACKTRACE_DEPTH_MAXIMUM  32
#define BACKTRACE_STACK_SPAN     (64 * 1024)   /* walk limit when the stack does not belong to a thread */
#define PANIC_TEXT_COLOR         0xFFFFFF
#define PANIC_BACKGROUND_COLOR   0x2B0000      /* docs/testing.md: the panic boot checks this colour on screen */
#define EXCEPTION_PAGE_FAULT     14
#define EXCEPTION_MACHINE_CHECK  18
#define NULL_PAGE_END            4096
#define MICROSECONDS_PER_SECOND  1000000u

static volatile uint32_t panic_cpu = PANIC_NO_CPU;
static char panic_line[PANIC_LINE_SIZE];   /* only the panicking CPU writes it */

static const char *const exception_names[32] = {
    "#DE Divide Error",        "#DB Debug",                  "NMI",                    "#BP Breakpoint",
    "#OF Overflow",            "#BR Bound Range",            "#UD Invalid Opcode",     "#NM Device Not Available",
    "#DF Double Fault",        "Coprocessor Segment Overrun", "#TS Invalid TSS",       "#NP Segment Not Present",
    "#SS Stack-Segment Fault", "#GP General Protection Fault", "#PF Page Fault",        "Reserved 15",
    "#MF x87 Floating-Point",  "#AC Alignment Check",        "#MC Machine Check",      "#XM SIMD Floating-Point",
    "#VE Virtualization",      "#CP Control Protection",     "Reserved 22",            "Reserved 23",
    "Reserved 24",             "Reserved 25",                "Reserved 26",            "Reserved 27",
    "#HV Hypervisor Injection", "#VC VMM Communication",     "#SX Security",           "Reserved 31",
};

const char *exception_name(uint64_t vector) {
    return vector < 32 ? exception_names[vector] : "device interrupt";
}

static void __attribute__((noreturn)) halt_this_cpu(void) {
    for (;;) __asm__ volatile("cli; hlt");
}

/* ── Panic console: polled serial plus the framebuffer, no locks ─────── */

static void panic_write(const char *text) {
    serial_panic_write(text);
    fb_puts(text);
    log_store_from_nmi(LOG_EMERGENCY, text[0] == '\n' ? text + 1 : text);   /* the report reaches pstore through the log */
}

static void panic_print(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void panic_print(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    format_text_arguments(panic_line, sizeof(panic_line), format, arguments);
    va_end(arguments);
    panic_write(panic_line);
}

static void panic_print_address(uint64_t address) {
    uint64_t offset, size;
    const char *name = kernel_symbols_lookup(address, &offset, &size);
    if (name) panic_print(" [<%016lx>] %s+0x%lx/0x%lx\n", address, name, offset, size);
    else panic_print(" [<%016lx>] ?\n", address);
}

/* ── Machine state ───────────────────────────────────────────────────── */

static uint64_t read_cr0(void) { uint64_t value; __asm__ volatile("mov %%cr0, %0" : "=r"(value)); return value; }
static uint64_t read_cr2(void) { uint64_t value; __asm__ volatile("mov %%cr2, %0" : "=r"(value)); return value; }
static uint64_t read_cr3(void) { uint64_t value; __asm__ volatile("mov %%cr3, %0" : "=r"(value)); return value; }
static uint64_t read_cr4(void) { uint64_t value; __asm__ volatile("mov %%cr4, %0" : "=r"(value)); return value; }

static const char *personality_name(personality_t personality) {
    switch (personality) {
    case PERSONALITY_LINUX:   return "Linux";
    case PERSONALITY_WINDOWS: return "Windows";
    case PERSONALITY_MACOS:   return "macOS";
    default:                  return "kernel";
    }
}

static thread_t *current_thread_or_null(void) {
    per_cpu_t *cpu = per_cpu_from_msr();
    return cpu ? cpu->current_thread : NULL;
}

static uint32_t current_cpu_index(void) {
    per_cpu_t *cpu = per_cpu_from_msr();
    return cpu ? cpu->index : 0;
}

static void panic_print_task(void) {
    thread_t *thread = current_thread_or_null();
    uint32_t cpu = current_cpu_index();
    if (thread && thread->process)
        panic_print("CPU: %u PID: %lu TID: %lu (%s)\n", cpu, thread->process->pid, thread->tid,
                    personality_name(thread->process->personality));
    else
        panic_print("CPU: %u PID: - (boot or idle context)\n", cpu);
}

static void panic_print_registers(const trap_frame_t *frame) {
    uint64_t offset, size;
    const char *name = kernel_symbols_lookup(frame->rip, &offset, &size);
    panic_print("RIP: %04lx:%016lx %s+0x%lx/0x%lx\n", frame->cs, frame->rip, name ? name : "?", name ? offset : 0,
                name ? size : 0);
    panic_print("RSP: %04lx:%016lx RFLAGS: %08lx ERROR: %04lx\n", frame->ss, frame->rsp, frame->rflags,
                frame->error_code);
    panic_print("RAX: %016lx RBX: %016lx RCX: %016lx\n", frame->rax, frame->rbx, frame->rcx);
    panic_print("RDX: %016lx RSI: %016lx RDI: %016lx\n", frame->rdx, frame->rsi, frame->rdi);
    panic_print("RBP: %016lx R08: %016lx R09: %016lx\n", frame->rbp, frame->r8, frame->r9);
    panic_print("R10: %016lx R11: %016lx R12: %016lx\n", frame->r10, frame->r11, frame->r12);
    panic_print("R13: %016lx R14: %016lx R15: %016lx\n", frame->r13, frame->r14, frame->r15);
}

static void panic_print_control_registers(void) {
    panic_print("CR0: %016lx CR2: %016lx CR3: %016lx CR4: %016lx\n", read_cr0(), read_cr2(), read_cr3(), read_cr4());
}

/* The banks that hold an error: what the CPU knows about a machine check. */
static void panic_print_machine_check(void) {
    panic_print("MCG_STATUS: %016lx\n", machine_check_global_status());
    for (uint32_t bank = 0; bank < machine_check_bank_count(); bank++) {
        uint64_t status, address, misc;
        machine_check_bank_read(bank, &status, &address, &misc);
        if (status & MACHINE_CHECK_STATUS_VALID)
            panic_print("[MCE] bank %u: status %016lx address %016lx misc %016lx\n", bank, status, address, misc);
    }
}

/* Highest address the frame-pointer walk may read: the thread's stack top, or a fixed span above the first frame. */
static uint64_t backtrace_stack_limit(uint64_t frame_pointer) {
    thread_t *thread = current_thread_or_null();
    uint64_t top = thread ? (uint64_t)thread->kernel_stack : 0;
    if (top && frame_pointer < top && top - frame_pointer <= KERNEL_STACK_SIZE) return top;
    return frame_pointer + BACKTRACE_STACK_SPAN;
}

/* Frame-pointer walk: every frame holds the caller's frame pointer, then the return address. */
static void panic_print_backtrace(uint64_t instruction_pointer, uint64_t frame_pointer) {
    panic_write("Call trace:\n");
    panic_print_address(instruction_pointer);
    uint64_t limit = backtrace_stack_limit(frame_pointer);
    for (int depth = 0; depth < BACKTRACE_DEPTH_MAXIMUM; depth++) {
        if (frame_pointer < KERNEL_SPACE_START || (frame_pointer & 7) || frame_pointer + 16 > limit) break;
        const uint64_t *frame = (const uint64_t *)frame_pointer;
        if (frame[1] < KERNEL_SPACE_START) break;
        panic_print_address(frame[1]);
        if (frame[0] <= frame_pointer) break;
        frame_pointer = frame[0];
    }
}

/* ── Panic sequence ──────────────────────────────────────────────────── */

/* Claims the panic for this CPU; a second CPU stops, a nested panic on the same CPU only reports itself. */
static void panic_begin(const char *reason) {
    __asm__ volatile("cli");
    uint32_t cpu = current_cpu_index();
    uint32_t expected = PANIC_NO_CPU;
    if (!__atomic_compare_exchange_n(&panic_cpu, &expected, cpu, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        if (expected != cpu) halt_this_cpu();
        serial_panic_write("\n[PANIC] nested panic: ");
        serial_panic_write(reason);
        serial_panic_write("\n");
        halt_this_cpu();
    }
    if (per_cpu_from_msr()) smp_stop_other_cpus();
    log_panic_flush();
    fb_console_takeover(PANIC_TEXT_COLOR, PANIC_BACKGROUND_COLOR);
    panic_print("\n[PANIC] Kernel panic - not syncing: %s\n", reason);
    panic_print_task();
}

/* The machine is dead: waiting out panic=N on the clock is the only way left, as in Linux. */
static void __attribute__((noreturn)) reboot_after(int64_t timeout_seconds) {
    if (timeout_seconds > 0) {
        panic_print("Rebooting in %ld seconds..\n", timeout_seconds);
        for (int64_t second = 0; second < timeout_seconds; second++) system_timer_delay_microseconds(MICROSECONDS_PER_SECOND);
    }
    system_power_reset_machine();
    halt_this_cpu();
}

static void panic_end(const char *reason) __attribute__((noreturn));
static void panic_end(const char *reason) {
    panic_print("---[ end Kernel panic - not syncing: %s ]---\n", reason);
    pstore_dump_panic();
    int64_t timeout_seconds = boot_parameters.panic_reboot_seconds;
    if (timeout_seconds != 0) reboot_after(timeout_seconds);
    halt_this_cpu();
}

void kernel_panic(const char *format, ...) {
    char reason[PANIC_REASON_SIZE];
    va_list arguments;
    va_start(arguments, format);
    format_text_arguments(reason, sizeof(reason), format, arguments);
    va_end(arguments);
    panic_begin(reason);
    panic_print_control_registers();
    const uint64_t *own_frame = __builtin_frame_address(0);
    panic_print_backtrace(own_frame[1], own_frame[0]);
    panic_end(reason);
}

void kernel_panic_exception(const trap_frame_t *frame, uint64_t fault_address) {
    char reason[PANIC_REASON_SIZE];
    if (frame->vector == EXCEPTION_PAGE_FAULT && fault_address < NULL_PAGE_END)
        format_text(reason, sizeof(reason), "Fatal exception %s: kernel NULL pointer dereference, address %016lx",
                    exception_name(frame->vector), fault_address);
    else if (frame->vector == EXCEPTION_PAGE_FAULT)
        format_text(reason, sizeof(reason), "Fatal exception %s at address %016lx", exception_name(frame->vector),
                    fault_address);
    else
        format_text(reason, sizeof(reason), "Fatal exception %s", exception_name(frame->vector));
    panic_begin(reason);
    panic_print_registers(frame);
    if (frame->vector == EXCEPTION_MACHINE_CHECK) panic_print_machine_check();
    panic_print_control_registers();
    if (TRAP_FRAME_USER_MODE(frame)) panic_write("Call trace: (user mode)\n");
    else panic_print_backtrace(frame->rip, frame->rbp);
    panic_end(reason);
}

void user_fault_terminate(const trap_frame_t *frame, uint64_t fault_address) {
    thread_t *thread = current_thread_or_null();
    process_t *process = thread ? thread->process : NULL;
    log_write(LOG_WARNING, "[fault] %s process %lu killed: %s at rip %lx, address %lx",
              process ? personality_name(process->personality) : "unknown", process ? process->pid : 0,
              exception_name(frame->vector), frame->rip, frame->vector == EXCEPTION_PAGE_FAULT ? fault_address : 0);
    process_exit_current(PROCESS_EXIT_STATUS_FAULT);
}

void sysrq_handle(char key) {
    if (key != 'c') {
        serial_puts("sysrq: HELP : crash(c)\n");
        return;
    }
    serial_puts("sysrq: Trigger a crash\n");
    volatile uint64_t null_address = 0;
    __asm__ volatile("movl $1, (%0)" :: "r"(null_address) : "memory");
}
