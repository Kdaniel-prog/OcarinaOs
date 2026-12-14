#include "task.h"
#include "cpu/msr.h"
#include "elf_loader.h"
#include "cpu/gdt.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/pmm.h"
#include <stddef.h>

#define SHEBANG_LINE_MAX       256
#define SHEBANG_EXTRA_ARGUMENTS 3
#define RFLAGS_DEFAULT         0x202
#define FPU_CONTROL_WORD_DEFAULT 0x037F
#define MXCSR_DEFAULT          0x1F80
#define FXSAVE_MXCSR_OFFSET    24
#define FXSAVE_SIZE            512
#define MSR_FS_BASE            0xC0000100

typedef struct exec_request {
    char               path[VFS_PATH_MAX];
    const char *const *argv;
    const char       **argv_storage;   /* rebuilt argv after a #! line */
    char              *shebang_line;
    char              *script_path;
} exec_request_t;

static void exec_request_free(exec_request_t *request) {
    kfree(request->argv_storage);
    kfree(request->shebang_line);
    kfree(request->script_path);
    kfree(request);
}

static int is_space(char character) { return character == ' ' || character == '\t'; }

/* Replaces argv with [interpreter, optional argument, script path, argv[1..]]. */
static int apply_shebang(exec_request_t *request, const char *line) {
    char *copy = kmalloc(SHEBANG_LINE_MAX);
    if (!copy) return -ENOMEM;
    string_copy(copy, line + 2, SHEBANG_LINE_MAX);
    char *cursor = copy;
    while (*cursor && *cursor != '\n') cursor++;
    *cursor = '\0';
    cursor = copy;
    while (is_space(*cursor)) cursor++;
    char *interpreter = cursor;
    while (*cursor && !is_space(*cursor)) cursor++;
    char *argument = NULL;
    if (*cursor) {
        *cursor++ = '\0';
        while (is_space(*cursor)) cursor++;
        if (*cursor) {
            argument = cursor;
            char *end = argument + string_length(argument);
            while (end > argument && is_space(end[-1])) *--end = '\0';
        }
    }
    if (!*interpreter) { kfree(copy); return -ENOEXEC; }

    int old_count = 0;
    while (request->argv && request->argv[old_count]) old_count++;
    const char **arguments = kmalloc((uint64_t)(old_count + SHEBANG_EXTRA_ARGUMENTS + 1) * sizeof(char *));
    char *script = kmalloc(VFS_PATH_MAX);
    if (!arguments || !script) { kfree(copy); kfree(arguments); kfree(script); return -ENOMEM; }
    string_copy(script, request->path, VFS_PATH_MAX);
    int count = 0;
    arguments[count++] = interpreter;
    if (argument) arguments[count++] = argument;
    arguments[count++] = script;
    for (int index = 1; index < old_count; index++) arguments[count++] = request->argv[index];
    arguments[count] = NULL;

    request->argv_storage = arguments;
    request->script_path = script;
    request->argv = arguments;
    request->shebang_line = copy;
    string_copy(request->path, interpreter, VFS_PATH_MAX);
    return 0;
}

static void release_fpu_and_tls(void) {
    thread_t *thread = sched_current();
    thread->fs_base = 0;
    uint8_t *state = thread->fpu_state;
    memory_set(state, 0, FXSAVE_SIZE);
    *(uint16_t *)state = FPU_CONTROL_WORD_DEFAULT;
    *(uint32_t *)(state + FXSAVE_MXCSR_OFFSET) = MXCSR_DEFAULT;
    __asm__ volatile ("fxrstor (%0)" :: "r"(state) : "memory");
    msr_write(MSR_FS_BASE, 0);
}

static void kill_other_threads(linux_process_t *process, thread_t *self) {
    for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        if (thread == self || thread->state == THREAD_DEAD) continue;
        thread->linux_thread->killed = 1;
        if (thread->linux_thread->sleeping) sched_wake(thread);
    }
}

/* execve in a multi-threaded process (Linux de_thread): the others are killed, then freed by the reaper; a second exec fails. */
static int stop_other_threads(linux_process_t *process) {
    linux_thread_t *self = linux_current_thread();
    if (process->exec_in_progress || signal_fatal_pending(self)) return -EAGAIN;
    process->exec_in_progress = 1;
    kill_other_threads(process, self->thread);
    int result = 0;
    while (process->process->threads != self->thread || self->thread->process_next) {
        if (linux_wait_queue_sleep_killable(&process->thread_released) == WAIT_INTERRUPTED) { result = -EAGAIN; break; }
    }
    process->exec_in_progress = 0;
    return result;
}

static int64_t exec_fail(exec_request_t *request, address_space_t *space, pagemap_t *pagemap, int64_t result) {
    if (space) address_space_release(space);
    else if (pagemap) pmm_free(pagemap);
    exec_request_free(request);
    return result;
}

static void set_command_name(linux_process_t *process, const char *path) {
    const char *name = path;
    for (const char *cursor = path; *cursor; cursor++) if (*cursor == '/') name = cursor + 1;
    string_copy(process->command_name, name, sizeof(process->command_name));
}

static int load_image(exec_request_t *request, address_space_t *space, elf_image_t *main_image,
                      uint64_t *entry, uint64_t *interpreter_base) {
    for (int depth = 0; ; depth++) {
        vnode_t *file = NULL;
        int result = vfs_lookup(request->path, &file);
        if (result < 0) return result;
        char line[SHEBANG_LINE_MAX];
        int64_t length = file->type != VFS_TYPE_REG ? 0 : vfs_read(file, line, 0, sizeof(line) - 1);
        int is_script = length >= 2 && line[0] == '#' && line[1] == '!';
        if (file->type != VFS_TYPE_REG) result = file->type == VFS_TYPE_DIR ? -EISDIR : -EACCES;
        else if (length < 2) result = -ENOEXEC;
        else if (!is_script) result = elf_load(space, file, space->layout.executable_base, main_image);
        vnode_release(file);
        if (result < 0) return result;
        if (is_script) {
            if (depth > 0) return -ELOOP;   /* the interpreter of a script must be an ELF file */
            line[length] = '\0';
            result = apply_shebang(request, line);
            if (result < 0) return result;
            continue;
        }
        *entry = main_image->entry;
        *interpreter_base = 0;
        if (main_image->interpreter[0]) {
            vnode_t *interpreter = NULL;
            result = vfs_lookup(main_image->interpreter, &interpreter);
            if (result < 0) return result;
            elf_image_t interpreter_image;
            result = elf_load(space, interpreter, space->layout.mmap_top, &interpreter_image);
            vnode_release(interpreter);
            if (result < 0) return result;
            *entry = interpreter_image.entry;
            *interpreter_base = interpreter_image.load_base;
        }
        return *entry < USER_SPACE_END ? 0 : -EINVAL;   /* Linux BAD_ADDR(elf_entry) */
    }
}

int64_t linux_exec(linux_process_t *process, const char *path, const char *const *argv,
                   const char *const *envp, trap_frame_t *frame) {
    exec_request_t *request = kmalloc(sizeof(exec_request_t));
    if (!request) return -ENOMEM;
    memory_set(request, 0, sizeof(*request));
    request->argv = argv;
    int64_t result = vfs_path_join(process->current_directory, path, request->path);
    /* busybox runs its applets by executing itself through this magic link */
    if (string_equal(request->path, "/proc/self/exe")) string_copy(request->path, process->executable_path, VFS_PATH_MAX);
    pagemap_t *pagemap = vmm_new_pagemap();
    address_space_t *space = pagemap ? address_space_create(pagemap) : NULL;
    if (!space) result = -ENOMEM;
    else address_space_choose_layout(space, !(process->execution_domain & ADDR_NO_RANDOMIZE));

    elf_image_t main_image;
    uint64_t entry = 0, interpreter_base = 0;
    int64_t stack_pointer = 0;
    if (result == 0) result = load_image(request, space, &main_image, &entry, &interpreter_base);
    if (result == 0) {
        stack_pointer = elf_build_stack(space, request->argv, envp, &main_image, interpreter_base, request->path);
        if (stack_pointer < 0) result = stack_pointer;
    }
    if (result < 0) return exec_fail(request, space, pagemap, result);
    int is_current = process == linux_current_process();
    if (is_current) {
        result = stop_other_threads(process);
        if (result < 0) return exec_fail(request, space, pagemap, result);
    }

    /* Point of no return: the old image is discarded. */
    if (is_current) linux_thread_release_user_memory(linux_current_thread());
    space->brk_start = space->brk_end = main_image.image_end + space->layout.brk_gap;
    if (process->files) fd_table_close_on_exec(process->files);
    signal_reset_on_exec(process);
    address_space_t *old_space = process->address_space;
    process->address_space = space;
    process->process->pagemap = pagemap;
    if (is_current) {
        vmm_switch_pagemap(pagemap);
        release_fpu_and_tls();
        linux_current_thread()->alternate_stack.ss_flags = SS_DISABLE;
    }
    if (old_space) address_space_release(old_space);

    memory_set(frame, 0, sizeof(*frame));
    frame->rip    = entry;
    frame->rsp    = (uint64_t)stack_pointer;
    frame->rflags = RFLAGS_DEFAULT;
    frame->cs     = GDT_USER_CS | 3;
    frame->ss     = GDT_USER_SS | 3;
    string_copy(process->executable_path, request->path, VFS_PATH_MAX);
    set_command_name(process, request->path);
    linux_release_vfork_parent(process);
    exec_request_free(request);
    return 0;
}
