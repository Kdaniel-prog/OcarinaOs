/* kernel/compatibility/linux/process/proc/process_information.c — the text of /proc/<pid>/{stat,statm,status,limits,comm,cmdline,environ,maps,oom_*}; see docs/kernel/linux-abi.md ("proc"). */
#include "process_filesystem.h"
#include "compatibility/linux/memory/reclaim/out_of_memory.h"
#include "compatibility/linux/terminal/terminal.h"
#include "compatibility/linux/vdso/vdso_data.h"
#include "sched/sched.h"
#include "vfs/cache/dentry.h"
#include "hal/platform/time/system_timer.h"

#define KILOBYTES_PER_PAGE      4
#define BYTES_PER_KILOBYTE      1024
#define STATUS_VALUE_WIDTH      8
#define PRIORITY_BASE           20          /* stat field 18 is nice + 20 */
#define SIGNAL_MASK_DIGITS      16
#define CAPABILITY_DIGITS       16
#define LINE_CAPACITY           (VFS_PATH_MAX + 128)
#define RESOURCE_NAME_WIDTH     26
#define LIMIT_COLUMN_WIDTH      21
#define LIMIT_COLUMN_UNITS      10
#define STACK_REGION_NAME       "[stack]"
#define HEAP_REGION_NAME        "[heap]"
#define VDSO_REGION_NAME        "[vdso]"
#define VDSO_DATA_REGION_NAME   "[vvar]"
#define OWN_COMMAND_LENGTH      15

/* ── State, memory and signal values shared by stat and status ───────── */

static char state_letter(const process_view_t *view) {
    if (view->process->zombie) return 'Z';
    if (view->process->stopped) return 'T';
    if (!view->thread) return 'S';
    return view->thread->thread->state == THREAD_RUNNING || view->thread->thread->state == THREAD_READY ? 'R' : 'S';
}

static const char *state_name(char letter) {
    switch (letter) {
    case 'R': return "running";
    case 'T': return "stopped";
    case 'Z': return "zombie";
    default:  return "sleeping";
    }
}

static address_space_t *view_space(const process_view_t *view) {
    return view->process->zombie ? NULL : view->process->address_space;
}

static void signal_masks(const linux_process_t *process, uint64_t *ignored, uint64_t *caught) {
    *ignored = *caught = 0;
    if (!process->signal_handlers) return;
    for (int signal = 1; signal <= LINUX_SIGNAL_COUNT; signal++) {
        uint64_t handler = process->signal_handlers->actions[signal - 1].sa_handler;
        if (handler == SIG_IGN) *ignored |= 1ULL << (signal - 1);
        else if (handler != SIG_DFL) *caught |= 1ULL << (signal - 1);
    }
}

static uint64_t ticks_since_boot(uint64_t nanoseconds) { return accounting_clock_ticks(nanoseconds); }

/* ── /proc/<pid>/stat ───────────────────────────────────────────────── */

static void stat_append_number(text_t *text, uint64_t value) {
    text_append_character(text, ' ');
    text_append_decimal(text, value);
}

static void stat_append_signed(text_t *text, int64_t value) {
    text_append_character(text, ' ');
    text_append_signed_decimal(text, value);
}

static void stat_append_signal_fields(const process_view_t *view, text_t *text) {
    const linux_process_t *process = view->process;
    const linux_thread_t *signals = view->thread;
    uint64_t ignored, caught;
    signal_masks(view->process, &ignored, &caught);
    stat_append_number(text, signals ? signals->pending.mask | process->shared_pending.mask : 0);
    stat_append_number(text, signals ? signals->blocked_signals : 0);
    stat_append_number(text, ignored);
    stat_append_number(text, caught);
}

/* The fields from wchan to the exit code. */
static void stat_append_tail(const process_view_t *view, const address_space_t *space, text_t *text) {
    const linux_process_t *process = view->process;
    stat_append_number(text, 0);                                             /* wchan */
    stat_append_number(text, 0);                                             /* nswap */
    stat_append_number(text, 0);                                             /* cnswap */
    stat_append_signed(text, process->exit_signal);
    stat_append_number(text, view->thread ? view->thread->thread->cpu : 0);
    stat_append_number(text, 0);                                             /* rt_priority */
    stat_append_number(text, 0);                                             /* policy */
    stat_append_number(text, 0);                                             /* delayacct_blkio_ticks */
    stat_append_number(text, 0);                                             /* guest_time */
    stat_append_number(text, 0);                                             /* cguest_time */
    stat_append_number(text, 0);                                             /* start_data */
    stat_append_number(text, 0);                                             /* end_data */
    stat_append_number(text, space ? space->brk_start : 0);
    stat_append_number(text, space ? space->argument_start : 0);
    stat_append_number(text, space ? space->argument_end : 0);
    stat_append_number(text, space ? space->environment_start : 0);
    stat_append_number(text, space ? space->environment_end : 0);
    stat_append_signed(text, process->zombie ? process->wait_status : 0);
    text_append_character(text, '\n');
}

void process_information_stat(const process_view_t *view, text_t *text) {
    linux_process_t *process = view->process;
    address_space_t *space = view_space(view);
    accounting_totals_t own;
    accounting_process(process, &own);
    address_space_usage_t usage = { 0 };
    if (space) address_space_usage(space, &usage);
    int nice = view->thread ? view->thread->thread->nice : 0;
    text_append_signed_decimal(text, linux_pid(process));
    text_append(text, " (");
    text_append(text, process->command_name);
    text_append(text, ") ");
    text_append_character(text, state_letter(view));
    stat_append_signed(text, process->parent ? linux_pid(process->parent) : 0);
    stat_append_signed(text, process->process_group);
    stat_append_signed(text, process->session);
    stat_append_number(text, terminal_process_device(process));              /* tty_nr */
    stat_append_signed(text, terminal_process_foreground_group(process));   /* tpgid */
    stat_append_number(text, 0);                                             /* flags */
    stat_append_number(text, own.minor_faults);
    stat_append_number(text, process->children.minor_faults);
    stat_append_number(text, own.major_faults);
    stat_append_number(text, process->children.major_faults);
    stat_append_number(text, ticks_since_boot(own.user_nanoseconds));
    stat_append_number(text, ticks_since_boot(own.system_nanoseconds));
    stat_append_number(text, ticks_since_boot(process->children.user_nanoseconds));
    stat_append_number(text, ticks_since_boot(process->children.system_nanoseconds));
    stat_append_signed(text, PRIORITY_BASE + nice);
    stat_append_signed(text, nice);
    stat_append_number(text, (uint64_t)process->live_threads);
    stat_append_number(text, 0);                                             /* itrealvalue */
    stat_append_number(text, ticks_since_boot(process->start_nanoseconds));
    stat_append_number(text, space ? space->total_bytes : 0);                /* vsize */
    stat_append_number(text, usage.resident_pages);
    stat_append_number(text, process->resource_limits[RLIMIT_RSS].rlim_cur);
    stat_append_number(text, 0);                                             /* startcode */
    stat_append_number(text, 0);                                             /* endcode */
    stat_append_number(text, space ? space->layout.stack_top : 0);           /* startstack */
    stat_append_number(text, 0);                                             /* kstkesp */
    stat_append_number(text, 0);                                             /* kstkeip */
    stat_append_signal_fields(view, text);
    stat_append_tail(view, space, text);
    text_append_character(text, '\n');
}

/* ── /proc/<pid>/statm: size resident shared text lib data dirty, in pages ── */

void process_information_statm(const process_view_t *view, text_t *text) {
    address_space_t *space = view_space(view);
    address_space_usage_t usage = { 0 };
    if (space) address_space_usage(space, &usage);
    text_append_decimal(text, space ? space->total_bytes / USER_PAGE_SIZE : 0);
    stat_append_number(text, usage.resident_pages);
    stat_append_number(text, 0);
    stat_append_number(text, 0);
    stat_append_number(text, 0);
    stat_append_number(text, space ? space->data_bytes / USER_PAGE_SIZE : 0);
    stat_append_number(text, 0);
    text_append_character(text, '\n');
}

/* ── /proc/<pid>/status ─────────────────────────────────────────────── */

static void status_text_line(text_t *text, const char *key, const char *value) {
    text_append(text, key);
    text_append(text, ":\t");
    text_append(text, value);
    text_append_character(text, '\n');
}

static void status_number_line(text_t *text, const char *key, int64_t value) {
    text_append(text, key);
    text_append(text, ":\t");
    text_append_signed_decimal(text, value);
    text_append_character(text, '\n');
}

static void status_memory_line(text_t *text, const char *key, uint64_t bytes) {
    text_append(text, key);
    text_append(text, ":\t");
    text_append_decimal_padded(text, bytes / BYTES_PER_KILOBYTE, STATUS_VALUE_WIDTH);
    text_append(text, " kB\n");
}

static void status_hex_line(text_t *text, const char *key, uint64_t value, int digits) {
    text_append(text, key);
    text_append(text, ":\t");
    text_append_hex(text, value, digits, 0);
    text_append_character(text, '\n');
}

static void status_identifiers(text_t *text, const char *key, const uint32_t values[4]) {
    text_append(text, key);
    for (int index = 0; index < 4; index++) {
        text_append_character(text, index ? '\t' : ':');
        if (!index) text_append_character(text, '\t');
        text_append_decimal(text, values[index]);
    }
    text_append_character(text, '\n');
}

static void status_groups(text_t *text, const credentials_t *credentials) {
    text_append(text, "Groups:\t");
    if (credentials->groups)
        for (uint32_t index = 0; index < credentials->groups->count; index++) {
            text_append_decimal(text, credentials->groups->identifiers[index]);
            text_append_character(text, ' ');
        }
    text_append_character(text, '\n');
}

static void status_cpu_list(text_t *text, uint64_t mask) {
    text_append(text, "Cpus_allowed_list:\t");
    int first = 1;
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(mask & (1ULL << cpu))) continue;
        int end = cpu;
        while (end + 1 < 64 && (mask & (1ULL << (end + 1)))) end++;
        if (!first) text_append_character(text, ',');
        first = 0;
        text_append_decimal(text, (uint64_t)cpu);
        if (end > cpu) { text_append_character(text, '-'); text_append_decimal(text, (uint64_t)end); }
        cpu = end;
    }
    text_append_character(text, '\n');
}

static void status_memory(text_t *text, const process_view_t *view) {
    address_space_t *space = view_space(view);
    if (!space) return;
    address_space_usage_t usage;
    address_space_usage(space, &usage);
    status_memory_line(text, "VmSize", space->total_bytes);
    status_memory_line(text, "VmLck", space->locked_bytes);
    status_memory_line(text, "VmHWM", accounting_peak_resident_pages(view->process) * USER_PAGE_SIZE);
    status_memory_line(text, "VmRSS", usage.resident_pages * USER_PAGE_SIZE);
    status_memory_line(text, "VmData", space->data_bytes);
    status_memory_line(text, "VmPTE", usage.page_table_pages * USER_PAGE_SIZE);
    status_memory_line(text, "VmSwap", usage.swapped_pages * USER_PAGE_SIZE);
}

static void status_capabilities(text_t *text, const credentials_t *credentials) {
    status_hex_line(text, "CapInh", credentials->inheritable, CAPABILITY_DIGITS);
    status_hex_line(text, "CapPrm", credentials->permitted, CAPABILITY_DIGITS);
    status_hex_line(text, "CapEff", credentials->effective, CAPABILITY_DIGITS);
    status_hex_line(text, "CapBnd", credentials->bounding, CAPABILITY_DIGITS);
    status_hex_line(text, "CapAmb", credentials->ambient, CAPABILITY_DIGITS);
}

static void status_signals(text_t *text, const process_view_t *view) {
    uint64_t ignored, caught;
    signal_masks(view->process, &ignored, &caught);
    const linux_thread_t *thread = view->thread;
    status_hex_line(text, "SigPnd", thread ? thread->pending.mask : 0, SIGNAL_MASK_DIGITS);
    status_hex_line(text, "ShdPnd", view->process->shared_pending.mask, SIGNAL_MASK_DIGITS);
    status_hex_line(text, "SigBlk", thread ? thread->blocked_signals : 0, SIGNAL_MASK_DIGITS);
    status_hex_line(text, "SigIgn", ignored, SIGNAL_MASK_DIGITS);
    status_hex_line(text, "SigCgt", caught, SIGNAL_MASK_DIGITS);
}

void process_information_status(const process_view_t *view, text_t *text) {
    linux_process_t *process = view->process;
    const credentials_t *credentials = linux_process_credentials(process);
    char letter = state_letter(view);
    status_text_line(text, "Name", process->command_name);
    status_hex_line(text, "Umask", process->umask, 4);
    text_append(text, "State:\t");
    text_append_character(text, letter);
    text_append(text, " (");
    text_append(text, state_name(letter));
    text_append(text, ")\n");
    status_number_line(text, "Tgid", linux_pid(process));
    status_number_line(text, "Pid", view->thread ? (int64_t)view->thread->thread->tid : linux_pid(process));
    status_number_line(text, "PPid", process->parent ? linux_pid(process->parent) : 0);
    status_number_line(text, "TracerPid", 0);
    if (credentials) {
        status_identifiers(text, "Uid", (const uint32_t[4]){ credentials->uid, credentials->euid, credentials->suid, credentials->fsuid });
        status_identifiers(text, "Gid", (const uint32_t[4]){ credentials->gid, credentials->egid, credentials->sgid, credentials->fsgid });
    }
    status_number_line(text, "FDSize", fd_table_capacity_of(process));
    if (credentials) status_groups(text, credentials);
    status_memory(text, view);
    status_number_line(text, "Threads", process->live_threads);
    status_signals(text, view);
    if (credentials) status_capabilities(text, credentials);
    status_number_line(text, "NoNewPrivs", view->thread ? view->thread->no_new_privileges : 0);
    uint64_t affinity = view->thread ? view->thread->thread->affinity_mask & sched_online_cpu_mask() : 0;
    status_hex_line(text, "Cpus_allowed", affinity, 1);
    status_cpu_list(text, affinity);
    accounting_totals_t totals;
    if (view->thread) accounting_thread(view->thread, &totals);
    else accounting_process(process, &totals);
    status_number_line(text, "voluntary_ctxt_switches", (int64_t)totals.voluntary_switches);
    status_number_line(text, "nonvoluntary_ctxt_switches", (int64_t)totals.involuntary_switches);
}

/* ── /proc/<pid>/limits ─────────────────────────────────────────────── */

typedef struct { const char *name; const char *units; } resource_description_t;

static const resource_description_t resource_descriptions[RLIM_NLIMITS - 1] = {
    { "Max cpu time", "seconds" }, { "Max file size", "bytes" }, { "Max data size", "bytes" },
    { "Max stack size", "bytes" }, { "Max core file size", "bytes" }, { "Max resident set", "bytes" },
    { "Max processes", "processes" }, { "Max open files", "files" }, { "Max locked memory", "bytes" },
    { "Max address space", "bytes" }, { "Max file locks", "locks" }, { "Max pending signals", "signals" },
    { "Max msgqueue size", "bytes" }, { "Max nice priority", "" }, { "Max realtime priority", "" },
};

static void limit_column(text_t *text, uint64_t value) {
    char digits[24];
    text_t column = TEXT_INITIALIZER(digits);
    if (value == RLIM_INFINITY) text_append(&column, "unlimited");
    else text_append_decimal(&column, value);
    text_append_left_aligned(text, digits, LIMIT_COLUMN_WIDTH);
}

void process_information_limits(const process_view_t *view, text_t *text) {
    text_append_left_aligned(text, "Limit", RESOURCE_NAME_WIDTH);
    text_append_left_aligned(text, "Soft Limit", LIMIT_COLUMN_WIDTH);
    text_append_left_aligned(text, "Hard Limit", LIMIT_COLUMN_WIDTH);
    text_append(text, "Units     \n");
    for (int resource = 0; resource < RLIM_NLIMITS - 1; resource++) {
        text_append_left_aligned(text, resource_descriptions[resource].name, RESOURCE_NAME_WIDTH);
        limit_column(text, view->process->resource_limits[resource].rlim_cur);
        limit_column(text, view->process->resource_limits[resource].rlim_max);
        text_append(text, resource_descriptions[resource].units);
        text_append_character(text, '\n');
    }
}

/* ── comm, oom_score, oom_score_adj ─────────────────────────────────── */

void process_information_comm(const process_view_t *view, text_t *text) {
    text_append_line(text, view->process->command_name);
}

/* execve and prctl(PR_SET_NAME) set the name under the process lock as well. */
int64_t process_information_comm_write(const process_view_t *view, const void *buffer, uint64_t length) {
    char name[OWN_COMMAND_LENGTH + 1];
    uint64_t kept = length < OWN_COMMAND_LENGTH ? length : OWN_COMMAND_LENGTH;
    memory_copy(name, buffer, kept);
    if (kept && name[kept - 1] == '\n') kept--;
    name[kept] = '\0';
    string_copy(view->process->command_name, name, sizeof(view->process->command_name));
    return (int64_t)length;
}

void process_information_oom_score(const process_view_t *view, text_t *text) {
    text_append_signed_decimal(text, linux_out_of_memory_score(view->process));
    text_append_character(text, '\n');
}

void process_information_oom_score_adjust(const process_view_t *view, text_t *text) {
    text_append_signed_decimal(text, view->process->oom_score_adjust);
    text_append_character(text, '\n');
}

/* "-12\n": a decimal in [OOM_SCORE_ADJUST_MINIMUM, OOM_SCORE_ADJUST_MAXIMUM]. */
static int oom_adjust_parse(const char *text, uint64_t length, int64_t *value) {
    int negative = length && text[0] == '-';
    uint64_t magnitude;
    if (!text_parse_decimal(text + negative, length - (uint64_t)negative, &magnitude)) return -EINVAL;
    if (magnitude > (negative ? -(int64_t)OOM_SCORE_ADJUST_MINIMUM : OOM_SCORE_ADJUST_MAXIMUM)) return -EINVAL;
    *value = negative ? -(int64_t)magnitude : (int64_t)magnitude;
    return 0;
}

/* Linux: lowering the adjustment needs CAP_SYS_RESOURCE. */
int64_t process_information_oom_score_adjust_write(const process_view_t *view, const void *buffer, uint64_t length) {
    int64_t value;
    if (oom_adjust_parse(buffer, length, &value) < 0) return -EINVAL;
    if (value < view->process->oom_score_adjust && !capable(CAP_SYS_RESOURCE)) return -EACCES;
    view->process->oom_score_adjust = (int16_t)value;
    return (int64_t)length;
}

/* ── cmdline and environ: the strings of the startup stack, read from the target's pages ── */

static int64_t space_range_read(address_space_t *space, const uint64_t range[2], void *buffer, const uint64_t window[2]) {
    if (range[0] >= range[1] || window[0] >= range[1] - range[0]) return 0;
    uint64_t available = range[1] - range[0] - window[0];
    return (int64_t)address_space_read(space, range[0] + window[0], buffer, window[1] < available ? window[1] : available);
}

/* The space is held by a reference: the read may sleep in a fault while the process execs or exits. */
static int64_t startup_strings_read(const process_view_t *view, int environment, void *buffer, const uint64_t window[2]) {
    address_space_t *space = linux_process_address_space_hold(view->process);
    if (!space) return 0;
    const uint64_t range[2] = { environment ? space->environment_start : space->argument_start,
                                environment ? space->environment_end : space->argument_end };
    int64_t result = space_range_read(space, range, buffer, window);
    address_space_release(space);
    return result;
}

int64_t process_information_cmdline(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length) {
    const uint64_t window[2] = { offset, length };
    return startup_strings_read(view, 0, buffer, window);
}

int64_t process_information_environ(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length) {
    const uint64_t window[2] = { offset, length };
    return startup_strings_read(view, 1, buffer, window);
}

/* ── /proc/<pid>/maps, streamed so a large address space is not buffered ── */

typedef struct {
    char    *buffer;
    uint64_t skip;        /* bytes of the file before the requested window */
    uint64_t capacity;
    uint64_t used;
    uint64_t position;    /* bytes of the file produced so far */
} output_window_t;

static void window_append(output_window_t *window, const char *data, uint64_t length) {
    for (uint64_t index = 0; index < length && window->used < window->capacity; index++, window->position++)
        if (window->position >= window->skip) window->buffer[window->used++] = data[index];
}

static void maps_permissions(text_t *text, const memory_region_t *region) {
    text_append_character(text, region->protection & PROT_READ ? 'r' : '-');
    text_append_character(text, region->protection & PROT_WRITE ? 'w' : '-');
    text_append_character(text, region->protection & PROT_EXEC ? 'x' : '-');
    text_append_character(text, region->kind == REGION_FILE_SHARED || region->kind == REGION_DEVICE ? 's' : 'p');
}

static void maps_name(text_t *text, const address_space_t *space, const memory_region_t *region) {
    if (region->vnode && region->vnode->aliases) {
        char path[VFS_PATH_MAX];
        if (dentry_path(region->vnode->aliases, path, sizeof(path)) == 0) text_append(text, path);
    } else if (region->grows_down) {
        text_append(text, STACK_REGION_NAME);
    } else if (space->vdso_image && region->range.start == space->vdso_image) {
        text_append(text, VDSO_REGION_NAME);
    } else if (space->vdso_image && region->range.start + VDSO_DATA_BYTES == space->vdso_image) {
        text_append(text, VDSO_DATA_REGION_NAME);
    } else if (region->kind == REGION_ANONYMOUS && space->brk_end > space->brk_start &&
               region->range.start >= space->brk_start && region->range.start < space->brk_end) {
        text_append(text, HEAP_REGION_NAME);
    }
}

static void maps_line(text_t *text, const address_space_t *space, const memory_region_t *region) {
    uint32_t device = region->vnode ? vfs_device_number(region->vnode) : 0;
    text_append_hex_short(text, region->range.start, 0);
    text_append_character(text, '-');
    text_append_hex_short(text, region->range.end, 0);
    text_append_character(text, ' ');
    maps_permissions(text, region);
    text_append_character(text, ' ');
    text_append_hex(text, region->vnode ? region->file_offset : 0, 8, 0);
    text_append_character(text, ' ');
    text_append_hex(text, vfs_device_major(device), 2, 0);
    text_append_character(text, ':');
    text_append_hex(text, vfs_device_minor(device), 2, 0);
    text_append_character(text, ' ');
    text_append_decimal(text, region->vnode ? region->vnode->inode_number : 0);
    text_append(text, "  ");
    maps_name(text, space, region);
    text_append_character(text, '\n');
}

int64_t process_information_maps(const process_view_t *view, void *buffer, uint64_t offset, uint64_t length) {
    address_space_t *space = linux_process_address_space_hold(view->process);
    if (!space) return 0;
    output_window_t window = { .buffer = buffer, .skip = offset, .capacity = length };
    char line[LINE_CAPACITY];
    address_space_shared_acquire(space);   /* mmap and munmap change the regions under the space lock alone */
    for (memory_region_t *region = address_space_next_region(space, 0); region && window.used < window.capacity;
         region = address_space_next_region(space, region->range.end)) {
        text_t text = TEXT_INITIALIZER(line);
        maps_line(&text, space, region);
        window_append(&window, line, text.length);
    }
    address_space_shared_release(space);
    address_space_release(space);
    return (int64_t)window.used;
}
