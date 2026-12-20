#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "compatibility/linux/io_uring/io_uring.h"
#include "compatibility/linux/vdso/vdso.h"
#include "hal/cpu/msr.h"
#include "elf_loader.h"
#include "hal/cpu/gdt.h"
#include "sched/sched.h"
#include "vfs/vfs_lock.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include <stddef.h>

#define SHEBANG_LINE_MAX       256
#define SHEBANG_EXTRA_ARGUMENTS 3
#define SHEBANG_DEPTH_MAX      1
#define RFLAGS_DEFAULT         0x202
#define FPU_CONTROL_WORD_DEFAULT 0x037F
#define MXCSR_DEFAULT          0x1F80
#define FXSAVE_MXCSR_OFFSET    24
#define FXSAVE_SIZE            512
#define MODE_SET_USER_ID       04000
#define MODE_SET_GROUP_ID      02000
#define MODE_GROUP_EXECUTE     00010
#define ROOT_UID               0
#define MMAP_PAGE_ZERO         0x0100000
#define ADDR_COMPAT_LAYOUT     0x0200000
#define READ_IMPLIES_EXEC      0x0400000
#define PER_CLEAR_ON_SETID     (READ_IMPLIES_EXEC | ADDR_NO_RANDOMIZE | ADDR_COMPAT_LAYOUT | MMAP_PAGE_ZERO)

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
    thread->gs_base = 0;
    uint8_t *state = thread->fpu_state;
    memory_set(state, 0, FXSAVE_SIZE);
    *(uint16_t *)state = FPU_CONTROL_WORD_DEFAULT;
    *(uint32_t *)(state + FXSAVE_MXCSR_OFFSET) = MXCSR_DEFAULT;
    __asm__ volatile ("fxrstor (%0)" :: "r"(state) : "memory");
    msr_write(MSR_FS_BASE, 0);
    msr_write(MSR_KERNEL_GS_BASE, 0);
}

/* Claims the exec under the process lock, so two threads never both kill the others; -EAGAIN if one already did. */
static int kill_other_threads(linux_process_t *process, linux_thread_t *self) {
    process_lock_acquire();
    int refused = process->exec_in_progress || signal_fatal_pending(self);
    if (!refused) {
        process->exec_in_progress = 1;
        for (thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
            if (thread == self->thread || thread->state == THREAD_DEAD) continue;
            thread->linux_thread->killed = 1;
            linux_thread_kick(thread);
        }
    }
    process_lock_release();
    return refused ? -EAGAIN : 0;
}

static int other_threads_released(void *context) {
    const thread_t *self = context;
    return self->process->threads == self && !self->process_next;
}

/* execve in a multi-threaded process (Linux de_thread): the others are killed, then freed by the reaper; a second exec fails. */
static int stop_other_threads(linux_process_t *process) {
    linux_thread_t *self = linux_current_thread();
    int result = kill_other_threads(process, self);
    if (result < 0) return result;
    while (!other_threads_released(self->thread)) {
        if (linux_wait_queue_sleep_killable(&process->thread_released, other_threads_released, self->thread) == WAIT_INTERRUPTED) {
            result = -EAGAIN;
            break;
        }
    }
    process_lock_acquire();
    process->exec_in_progress = 0;
    process_lock_release();
    return result;
}

static void set_command_name(linux_process_t *process, const char *path) {
    const char *name = path;
    for (const char *cursor = path; *cursor; cursor++) if (*cursor == '/') name = cursor + 1;
    string_copy(process->command_name, name, sizeof(process->command_name));
}

/* Follows at most one #! line to the ELF file that runs; returns it with a reference, or NULL and *error. */
static vnode_t *executable_resolve(exec_request_t *request, int *error) {
    for (int depth = 0; depth <= SHEBANG_DEPTH_MAX; depth++) {
        vnode_t *file = NULL;
        int result = vfs_lookup(request->path, &file);
        *error = result;
        if (result < 0) return NULL;
        char line[SHEBANG_LINE_MAX];
        int64_t length = file->type != VFS_TYPE_REG ? 0 : vfs_read(file, line, 0, sizeof(line) - 1);
        int is_script = length >= 2 && line[0] == '#' && line[1] == '!';
        if (file->type != VFS_TYPE_REG) result = file->type == VFS_TYPE_DIR ? -EISDIR : -EACCES;
        if (result == 0) result = vfs_permission(file, VFS_MAY_EXEC);
        if (result == 0 && length < 2) result = -ENOEXEC;
        if (result == 0 && !is_script) return file;
        vnode_release(file);
        *error = result;
        if (result < 0) return NULL;
        if (depth == SHEBANG_DEPTH_MAX) break;
        line[length] = '\0';
        *error = apply_shebang(request, line);
        if (*error < 0) return NULL;
    }
    *error = -ELOOP;   /* the interpreter of a script must be an ELF file */
    return NULL;
}

typedef struct exec_image {
    elf_image_t main;
    uint64_t    entry;              /* the interpreter's entry when there is one */
    uint64_t    interpreter_base;
} exec_image_t;

static int image_load(address_space_t *space, vnode_t *file, exec_image_t *image) {
    int result = elf_load(space, file, space->layout.executable_base, &image->main);
    if (result < 0) return result;
    image->entry = image->main.entry;
    image->interpreter_base = 0;
    if (image->main.interpreter[0]) {
        vnode_t *interpreter = NULL;
        result = vfs_lookup(image->main.interpreter, &interpreter);
        if (result < 0) return result;
        result = interpreter->type == VFS_TYPE_REG ? vfs_permission(interpreter, VFS_MAY_EXEC) : -EACCES;
        if (result < 0) { vnode_release(interpreter); return result; }
        elf_image_t interpreter_image;
        result = elf_load(space, interpreter, space->layout.mmap_top, &interpreter_image);
        vnode_release(interpreter);
        if (result < 0) return result;
        image->entry = interpreter_image.entry;
        image->interpreter_base = interpreter_image.load_base;
    }
    return image->entry < USER_SPACE_END ? 0 : -EINVAL;   /* Linux BAD_ADDR(elf_entry) */
}

typedef struct exec_credentials {
    credentials_t *credentials;
    int            secure;              /* AT_SECURE */
    int            clear_personality;   /* PER_CLEAR_ON_SETID */
} exec_credentials_t;

/* Linux bprm_fill_uid and cap_bprm_creds_from_file for a file without capabilities (docs/kernel/kernel-hardening.md, "Credentials"). */
static int exec_credentials_compute(const credentials_t *old, const vnode_t *file, int no_new_privileges, exec_credentials_t *out) {
    credentials_t *new_credentials = credentials_copy(old);
    if (!new_credentials) return -ENOMEM;
    int set_user = !no_new_privileges && (file->permissions & MODE_SET_USER_ID);
    int set_group = !no_new_privileges &&
                    (file->permissions & (MODE_SET_GROUP_ID | MODE_GROUP_EXECUTE)) == (MODE_SET_GROUP_ID | MODE_GROUP_EXECUTE);
    if (set_user) new_credentials->euid = file->uid;
    if (set_group) new_credentials->egid = file->gid;
    int effective = 0;
    new_credentials->permitted = 0;
    if (!(old->securebits & SECBIT_NOROOT)) {
        if (new_credentials->euid == ROOT_UID || new_credentials->uid == ROOT_UID)
            new_credentials->permitted = old->bounding | old->inheritable;
        effective = new_credentials->euid == ROOT_UID;
    }
    int is_setid = new_credentials->euid != old->uid || new_credentials->egid != old->gid;
    int gained = (new_credentials->permitted & ~old->permitted) != 0;
    if ((is_setid || gained) && no_new_privileges) {
        new_credentials->euid = new_credentials->uid;
        new_credentials->egid = new_credentials->gid;
        new_credentials->permitted &= old->permitted;
    }
    new_credentials->suid = new_credentials->fsuid = new_credentials->euid;
    new_credentials->sgid = new_credentials->fsgid = new_credentials->egid;
    if (is_setid) new_credentials->ambient = 0;
    new_credentials->permitted |= new_credentials->ambient;
    new_credentials->effective = effective ? new_credentials->permitted : new_credentials->ambient;
    new_credentials->securebits &= ~SECBIT_KEEP_CAPS;
    out->credentials = new_credentials;
    out->secure = is_setid || (new_credentials->uid != ROOT_UID &&
                               (effective || (new_credentials->permitted & ~new_credentials->ambient)));
    out->clear_personality = set_user || set_group || gained;
    return 0;
}

typedef struct exec_plan {
    exec_request_t    *request;
    exec_credentials_t credentials;
    uint32_t           execution_domain;
    pagemap_t         *pagemap;
    address_space_t   *space;
    exec_image_t       image;
    int64_t            stack_pointer;
} exec_plan_t;

static int64_t exec_fail(exec_plan_t *plan, int64_t result) {
    credentials_put(plan->credentials.credentials);
    if (plan->space) address_space_release(plan->space);
    else if (plan->pagemap) pmm_free(plan->pagemap);
    exec_request_free(plan->request);
    return result;
}

/* Builds the new address space with the image and its first stack; the old image stays untouched. */
static int exec_build(exec_plan_t *plan, vnode_t *file, const char *const *envp) {
    plan->pagemap = vmm_new_pagemap();
    if (!plan->pagemap) return -ENOMEM;
    plan->space = address_space_create(plan->pagemap);
    if (!plan->space) return -ENOMEM;
    address_space_choose_layout(plan->space, !(plan->execution_domain & ADDR_NO_RANDOMIZE));
    int result = image_load(plan->space, file, &plan->image);
    if (result < 0) return result;
    int64_t vdso_image = vdso_map(plan->space);
    if (vdso_image < 0) return (int)vdso_image;
    const credentials_t *ids = plan->credentials.credentials;
    elf_stack_request_t stack_request = {
        .argv = plan->request->argv, .envp = envp, .main_image = &plan->image.main,
        .interpreter_base = plan->image.interpreter_base, .vdso_image = (uint64_t)vdso_image, .executable_path = plan->request->path,
        .uid = ids ? ids->uid : ROOT_UID, .euid = ids ? ids->euid : ROOT_UID,
        .gid = ids ? ids->gid : ROOT_UID, .egid = ids ? ids->egid : ROOT_UID, .secure = plan->credentials.secure,
    };
    plan->stack_pointer = elf_build_stack(plan->space, &stack_request);
    return plan->stack_pointer < 0 ? (int)plan->stack_pointer : 0;
}

static void frame_reset(trap_frame_t *frame, uint64_t entry, uint64_t stack_pointer) {
    memory_set(frame, 0, sizeof(*frame));
    frame->rip    = entry;
    frame->rsp    = stack_pointer;
    frame->rflags = RFLAGS_DEFAULT;
    frame->cs     = GDT_USER_CS | 3;
    frame->ss     = GDT_USER_SS | 3;
}

/* Under the process lock: other processes read the pointer and the peak under it (wait4, prlimit). */
static address_space_t *address_space_swap(linux_process_t *process, const exec_plan_t *plan) {
    process_lock_acquire();
    address_space_t *old_space = process->address_space;
    if (old_space) accounting_space_detached(process, old_space);
    process->address_space = plan->space;
    process->process->pagemap = plan->pagemap;
    process_lock_release();
    return old_space;
}

/* Point of no return: the old image is discarded and nothing can fail any more. */
static void exec_install(linux_process_t *process, exec_plan_t *plan, trap_frame_t *frame) {
    int is_current = process == linux_current_process();
    if (is_current) {
        linux_thread_release_user_memory(linux_current_thread(), 0);
        linux_credentials_commit(plan->credentials.credentials);
    }
    io_uring_task_cancel(process);
    __atomic_store_n(&process->execution_domain, plan->execution_domain, __ATOMIC_RELAXED);
    plan->space->brk_start = plan->space->brk_end = plan->image.main.image_end + plan->space->layout.brk_gap;
    if (process->files) fd_table_close_on_exec(process->files);
    signal_reset_on_exec(process);
    address_space_t *old_space = address_space_swap(process, plan);
    linux_process_apply_memory_limits(process);
    if (is_current) {
        vmm_switch_pagemap(plan->pagemap);
        release_fpu_and_tls();
        linux_current_thread()->alternate_stack.ss_flags = SS_DISABLE;
    }
    if (old_space) address_space_release(old_space);
    frame_reset(frame, plan->image.entry, (uint64_t)plan->stack_pointer);
    process_lock_acquire();   /* setpgid, prctl and /proc read the image's names under it */
    process->executed = 1;
    string_copy(process->executable_path, plan->request->path, VFS_PATH_MAX);
    set_command_name(process, plan->request->path);
    process_lock_release();
    linux_release_vfork_parent(process);
    exec_request_free(plan->request);
}

/* The kernel-started init (process is not the caller) keeps the root credentials it is created with. */
int64_t linux_exec(linux_process_t *process, const char *path, const char *const *argv,
                   const char *const *envp, trap_frame_t *frame) {
    exec_plan_t plan;
    memory_set(&plan, 0, sizeof(plan));
    plan.request = kmalloc(sizeof(exec_request_t));
    if (!plan.request) return -ENOMEM;
    memory_set(plan.request, 0, sizeof(*plan.request));
    plan.request->argv = argv;
    int is_current = process == linux_current_process();
    vfs_lock_acquire();   /* chdir in another thread changes the cwd under it */
    int result = vfs_path_join(process->current_directory, path, plan.request->path);
    vfs_lock_release();
    if (result < 0) return exec_fail(&plan, result);
    /* busybox runs its applets by executing itself through this magic link */
    if (string_equal(plan.request->path, "/proc/self/exe")) {
        process_lock_acquire();
        string_copy(plan.request->path, process->executable_path, VFS_PATH_MAX);
        process_lock_release();
    }
    vnode_t *file = executable_resolve(plan.request, &result);
    if (!file) return exec_fail(&plan, result);
    if (is_current)
        result = exec_credentials_compute(current_credentials(), file, linux_current_thread()->no_new_privileges,
                                          &plan.credentials);
    plan.execution_domain = __atomic_load_n(&process->execution_domain, __ATOMIC_RELAXED) &
                            (plan.credentials.clear_personality ? ~(uint32_t)PER_CLEAR_ON_SETID : ~0U);
    if (result == 0) result = exec_build(&plan, file, envp);
    vnode_release(file);
    if (result == 0 && is_current) result = stop_other_threads(process);
    if (result < 0) return exec_fail(&plan, result);
    exec_install(process, &plan, frame);
    return 0;
}
