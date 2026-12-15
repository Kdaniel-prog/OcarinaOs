/* distribution/userspace/init/init.c — PID 1: starts and supervises the services in /etc/ocarina/services (docs/init.md). */
#include "syscall.h"
#include <stddef.h>

#define SERVICE_DIRECTORY        "/etc/ocarina/services"
#define PID_FILE_DIRECTORY       "/run/ocarina/"
#define SERVICE_LIMIT            16
#define SERVICE_NAME_LENGTH      32
#define SERVICE_FILE_SIZE        512
#define ARGUMENT_LIMIT           8
#define DEPENDENCY_LIMIT         4
#define PATH_LENGTH              96
#define DIRECTORY_BUFFER_SIZE    1024
#define NANOSECONDS_PER_SECOND   1000000000ULL
#define RESTART_DELAY_FIRST      (NANOSECONDS_PER_SECOND / 4)
#define RESTART_DELAY_MAXIMUM    (16 * NANOSECONDS_PER_SECOND)
#define STABLE_RUN_TIME          (10 * NANOSECONDS_PER_SECOND)   /* a run this long resets the restart delay */
#define SHUTDOWN_GRACE_TIME      (5 * NANOSECONDS_PER_SECOND)
#define EXECUTE_FAILED_STATUS    127

#define SYS_rt_sigprocmask  14
#define SYS_fork            57
#define SYS_execve          59
#define SYS_wait4           61
#define SYS_kill            62
#define SYS_mkdir           83
#define SYS_chmod           90
#define SYS_setsid          112
#define SYS_rt_sigtimedwait 128
#define SYS_sync            162
#define SYS_reboot          169
#define SYS_getdents64      217
#define SYS_clock_gettime   228
#define SYS_openat          257

#define AT_FDCWD            (-100)
#define OPEN_READ_ONLY      0
#define OPEN_WRITE_CREATE_TRUNCATE 01101   /* O_WRONLY | O_CREAT | O_TRUNC */
#define OPEN_DIRECTORY      0200000
#define ERROR_CHILD         10   /* ECHILD */
#define SIGNAL_KILL         9
#define SIGNAL_TERMINATE    15
#define SIGNAL_CHILD        17
#define SIGNAL_MASK_SET     2    /* SIG_SETMASK */
#define WAIT_NO_HANG        1
#define CLOCK_MONOTONIC     1
#define REBOOT_MAGIC        0xFEE1DEAD
#define REBOOT_MAGIC_SECOND 672274793
#define REBOOT_POWER_OFF    0x4321FEDC
#define SIGNAL_BIT(signal)  (1ULL << ((signal) - 1))

typedef enum { RESTART_NEVER, RESTART_ON_FAILURE, RESTART_ALWAYS } restart_policy_t;

typedef struct service {
    char             name[SERVICE_NAME_LENGTH];
    char             file[SERVICE_FILE_SIZE];   /* arguments point into it */
    char            *arguments[ARGUMENT_LIMIT + 1];
    char            *dependency_names[DEPENDENCY_LIMIT];
    int              dependency_count;
    restart_policy_t restart;
    int              out_of_memory_protected;   /* the OOM killer never picks it (OOMScoreAdjust=-1000) */
    int32_t          pid;            /* 0 while not running */
    int              started;        /* ran at least once: services listing it in after= may start */
    uint64_t         started_at;
    uint64_t         restart_delay;
    uint64_t         restart_at;     /* 0 = no restart pending */
} service_t;

typedef struct { int64_t seconds; int64_t nanoseconds; } time_value_t;

static service_t services[SERVICE_LIMIT];
static int service_count;
static int shutting_down;
static char *const service_environment[] = { "XDG_RUNTIME_DIR=/tmp", "HOME=/", "PATH=/usr/bin:/bin", NULL };

/* ── Small helpers ─────────────────────────────────────────────────────── */

static void log_text(const char *text) { sys_write(2, text, str_len(text)); }

static void log_number(int64_t number) {
    char digits[24];
    char *end = digits;
    if (number < 0) { *end++ = '-'; number = -number; }
    end = u32_to_dec(end, (uint32_t)number);
    sys_write(2, digits, (uint64_t)(end - digits));
}

static void text_append(char *destination, const char *source, uint64_t capacity) {
    uint64_t length = str_len(destination);
    while (*source && length + 1 < capacity) destination[length++] = *source++;
    destination[length] = '\0';
}

static int text_starts_with(const char *text, const char *prefix) {
    while (*prefix && *text == *prefix) { text++; prefix++; }
    return *prefix == '\0';
}

static int text_compare(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return (unsigned char)*left - (unsigned char)*right;
}

static uint64_t monotonic_nanoseconds(void) {
    time_value_t now;
    sc2(SYS_clock_gettime, CLOCK_MONOTONIC, &now);
    return (uint64_t)now.seconds * NANOSECONDS_PER_SECOND + (uint64_t)now.nanoseconds;
}

/* Splits text at spaces in place into at most limit words; returns the count. */
static int split_words(char *text, char **words, int limit) {
    int count = 0;
    while (*text) {
        while (*text == ' ') *text++ = '\0';
        if (!*text) break;
        if (count == limit) return count;
        words[count++] = text;
        while (*text && *text != ' ') text++;
    }
    return count;
}

/* ── Service files ─────────────────────────────────────────────────────── */

static void service_parse_line(service_t *service, char *line) {
    if (line[0] == '\0' || line[0] == '#') return;
    if (text_starts_with(line, "command=")) {
        int count = split_words(line + 8, service->arguments, ARGUMENT_LIMIT);
        service->arguments[count] = NULL;
    } else if (text_starts_with(line, "after=")) {
        service->dependency_count = split_words(line + 6, service->dependency_names, DEPENDENCY_LIMIT);
    } else if (str_eq(line, "oom_protect=yes")) {
        service->out_of_memory_protected = 1;
    } else if (text_starts_with(line, "restart=")) {
        const char *policy = line + 8;
        service->restart = str_eq(policy, "always") ? RESTART_ALWAYS :
                           str_eq(policy, "on-failure") ? RESTART_ON_FAILURE : RESTART_NEVER;
    } else {
        log_text("[init] "); log_text(service->name); log_text(": unknown line ignored: "); log_text(line); log_text("\n");
    }
}

static void service_parse(service_t *service) {
    char *line = service->file;
    while (*line) {
        char *end = line;
        while (*end && *end != '\n') end++;
        int last = *end == '\0';
        *end = '\0';
        service_parse_line(service, line);
        if (last) break;
        line = end + 1;
    }
}

static void service_load(const char *name) {
    service_t *service = &services[service_count];
    mem_set(service, 0, sizeof(*service));
    char path[PATH_LENGTH] = SERVICE_DIRECTORY "/";
    text_append(path, name, sizeof(path));
    text_append(service->name, name, sizeof(service->name));
    int descriptor = (int)sc4(SYS_openat, AT_FDCWD, path, OPEN_READ_ONLY, 0);
    if (descriptor < 0) return;
    int64_t length = sys_read(descriptor, service->file, SERVICE_FILE_SIZE - 1);
    sys_close(descriptor);
    if (length <= 0) return;
    service->file[length] = '\0';
    service_parse(service);
    if (!service->arguments[0]) { log_text("[init] "); log_text(name); log_text(": no command=, ignored\n"); return; }
    service->restart_delay = RESTART_DELAY_FIRST;
    service_count++;
}

typedef struct { uint64_t inode; int64_t offset; uint16_t record_length; uint8_t type; char name[]; } directory_entry_t;

typedef struct {
    char names[SERVICE_LIMIT][SERVICE_NAME_LENGTH];
    int  count;
} service_names_t;

/* Insertion in name order keeps the start order of independent services stable; at most SERVICE_LIMIT entries. */
static void service_name_insert(service_names_t *list, const char *name) {
    if (list->count == SERVICE_LIMIT) { log_text("[init] too many services, ignoring "); log_text(name); log_text("\n"); return; }
    int position = list->count++;
    for (; position > 0 && text_compare(list->names[position - 1], name) > 0; position--) {
        list->names[position][0] = '\0';
        text_append(list->names[position], list->names[position - 1], SERVICE_NAME_LENGTH);
    }
    list->names[position][0] = '\0';
    text_append(list->names[position], name, SERVICE_NAME_LENGTH);
}

static void services_load(void) {
    int descriptor = (int)sc4(SYS_openat, AT_FDCWD, SERVICE_DIRECTORY, OPEN_READ_ONLY | OPEN_DIRECTORY, 0);
    if (descriptor < 0) { log_text("[init] no " SERVICE_DIRECTORY "\n"); return; }
    static service_names_t list;
    char buffer[DIRECTORY_BUFFER_SIZE] __attribute__((aligned(8)));
    int64_t length;
    while ((length = sc3(SYS_getdents64, descriptor, buffer, sizeof(buffer))) > 0) {
        for (int64_t offset = 0; offset < length; ) {
            directory_entry_t *entry = (directory_entry_t *)(buffer + offset);
            if (entry->name[0] != '.') service_name_insert(&list, entry->name);
            offset += entry->record_length;
        }
    }
    sys_close(descriptor);
    for (int index = 0; index < list.count; index++) service_load(list.names[index]);
}

static service_t *service_find_by_name(const char *name) {
    for (int index = 0; index < service_count; index++) if (str_eq(services[index].name, name)) return &services[index];
    return NULL;
}

static service_t *service_find_by_pid(int32_t pid) {
    for (int index = 0; index < service_count; index++) if (services[index].pid == pid) return &services[index];
    return NULL;
}

/* ── Starting and supervising ──────────────────────────────────────────── */

static void pid_file_path(const service_t *service, char *path) {
    path[0] = '\0';
    text_append(path, PID_FILE_DIRECTORY, PATH_LENGTH);
    text_append(path, service->name, PATH_LENGTH);
    text_append(path, ".pid", PATH_LENGTH);
}

static void pid_file_write(const service_t *service) {
    char path[PATH_LENGTH], digits[16];
    pid_file_path(service, path);
    int descriptor = (int)sc4(SYS_openat, AT_FDCWD, path, OPEN_WRITE_CREATE_TRUNCATE, 0644);
    if (descriptor < 0) return;
    char *end = u32_to_dec(digits, (uint32_t)service->pid);
    *end++ = '\n';
    sys_write(descriptor, digits, (uint64_t)(end - digits));
    sys_close(descriptor);
}

static void out_of_memory_protect_self(void) {
    static const char minimum[] = "-1000";
    int64_t descriptor = sc3(SYS_open, "/proc/self/oom_score_adj", 1, 0);
    if (descriptor < 0) return;
    sys_write((int)descriptor, minimum, sizeof(minimum) - 1);
    sc1(SYS_close, descriptor);
}

static void child_execute(const service_t *service) {
    if (service->out_of_memory_protected) out_of_memory_protect_self();
    uint64_t empty_mask = 0;
    sc4(SYS_rt_sigprocmask, SIGNAL_MASK_SET, &empty_mask, 0, sizeof(empty_mask));
    sc0(SYS_setsid);
    sc3(SYS_execve, service->arguments[0], service->arguments, service_environment);
    log_text("[init] cannot execute "); log_text(service->arguments[0]); log_text("\n");
    sys_exit(EXECUTE_FAILED_STATUS);
}

static void service_start(service_t *service, uint64_t now) {
    int32_t pid = (int32_t)sc0(SYS_fork);
    if (pid == 0) child_execute(service);
    if (pid < 0) { service->restart_at = now + service->restart_delay; return; }
    log_text(service->started ? "[init] restarted " : "[init] started ");
    log_text(service->name); log_text(" (pid "); log_number(pid); log_text(")\n");
    service->pid = pid;
    service->started = 1;
    service->started_at = now;
    service->restart_at = 0;
    pid_file_write(service);
}

static int dependencies_started(const service_t *service) {
    for (int index = 0; index < service->dependency_count; index++) {
        service_t *dependency = service_find_by_name(service->dependency_names[index]);
        if (dependency && !dependency->started) return 0;
    }
    return 1;
}

/* Starts every service whose after= list has started, until nothing changes; cycles never start. */
static void services_start_ready(uint64_t now) {
    for (int progress = 1; progress; ) {
        progress = 0;
        for (int index = 0; index < service_count; index++) {
            service_t *service = &services[index];
            if (service->started || !dependencies_started(service)) continue;
            service_start(service, now);
            progress |= service->started;
        }
    }
}

static void service_exited(service_t *service, int status, uint64_t now) {
    char path[PATH_LENGTH];
    pid_file_path(service, path);
    sys_unlink(path);
    service->pid = 0;
    log_text("[init] "); log_text(service->name);
    if (status & 0x7F) { log_text(" killed by signal "); log_number(status & 0x7F); }
    else { log_text(" exited with status "); log_number((status >> 8) & 0xFF); }
    log_text("\n");
    int failed = status != 0;
    if (shutting_down || service->restart == RESTART_NEVER || (service->restart == RESTART_ON_FAILURE && !failed)) return;
    if (now - service->started_at >= STABLE_RUN_TIME) service->restart_delay = RESTART_DELAY_FIRST;
    service->restart_at = now + service->restart_delay;
    service->restart_delay = service->restart_delay * 2 > RESTART_DELAY_MAXIMUM ? RESTART_DELAY_MAXIMUM
                                                                                 : service->restart_delay * 2;
}

/* Reaps every exited child: services and orphans reparented to init. Returns 0 once no child is left. */
static int children_reap(uint64_t now) {
    for (;;) {
        int status = 0;
        int64_t pid = sc4(SYS_wait4, -1, &status, WAIT_NO_HANG, 0);
        if (pid == -ERROR_CHILD) return 0;
        if (pid <= 0) return 1;
        service_t *service = service_find_by_pid((int32_t)pid);
        if (service) service_exited(service, status, now);
    }
}

static void services_restart_due(uint64_t now) {
    for (int index = 0; index < service_count; index++) {
        service_t *service = &services[index];
        if (service->restart_at && service->restart_at <= now) service_start(service, now);
    }
}

static uint64_t next_restart_time(void) {
    uint64_t earliest = 0;
    for (int index = 0; index < service_count; index++) {
        uint64_t when = services[index].restart_at;
        if (when && (!earliest || when < earliest)) earliest = when;
    }
    return earliest;
}

/* Sleeps until a signal in mask arrives or the deadline (0 = none) passes; returns the signal or 0. */
static int signal_wait(uint64_t mask, uint64_t deadline) {
    if (!deadline) return (int)sc4(SYS_rt_sigtimedwait, &mask, 0, 0, sizeof(mask));
    uint64_t now = monotonic_nanoseconds();
    uint64_t remaining = deadline > now ? deadline - now : 0;
    time_value_t timeout = { (int64_t)(remaining / NANOSECONDS_PER_SECOND), (int64_t)(remaining % NANOSECONDS_PER_SECOND) };
    int64_t signal = sc4(SYS_rt_sigtimedwait, &mask, 0, &timeout, sizeof(mask));
    return signal > 0 ? (int)signal : 0;
}

/* SIGTERM to every process, SIGKILL to what is left after the grace time, then sync and power off. */
static void __attribute__((noreturn)) system_shutdown(void) {
    log_text("[init] shutting down\n");
    shutting_down = 1;
    sc2(SYS_kill, -1, SIGNAL_TERMINATE);
    uint64_t deadline = monotonic_nanoseconds() + SHUTDOWN_GRACE_TIME;
    while (children_reap(monotonic_nanoseconds()) && monotonic_nanoseconds() < deadline)
        signal_wait(SIGNAL_BIT(SIGNAL_CHILD), deadline);
    sc2(SYS_kill, -1, SIGNAL_KILL);
    deadline = monotonic_nanoseconds() + SHUTDOWN_GRACE_TIME;
    while (children_reap(monotonic_nanoseconds()) && monotonic_nanoseconds() < deadline)
        signal_wait(SIGNAL_BIT(SIGNAL_CHILD), deadline);
    sc0(SYS_sync);
    log_text("[init] powering off\n");
    sc4(SYS_reboot, REBOOT_MAGIC, REBOOT_MAGIC_SECOND, REBOOT_POWER_OFF, 0);
    log_text("[init] power off failed\n");
    for (;;) signal_wait(0, 0);
}

static void runtime_directories_create(void) {
    sc2(SYS_mkdir, "/run", 0755);
    sc2(SYS_mkdir, "/run/ocarina", 0755);
    sc2(SYS_mkdir, "/tmp", 01777);
    sc2(SYS_chmod, "/tmp", 01777);
}

void init_main(void) __attribute__((noreturn));   /* entry from start.asm */

void init_main(void) {
    uint64_t handled = SIGNAL_BIT(SIGNAL_CHILD) | SIGNAL_BIT(SIGNAL_TERMINATE);
    sc4(SYS_rt_sigprocmask, SIGNAL_MASK_SET, &handled, 0, sizeof(handled));
    runtime_directories_create();
    services_load();
    services_start_ready(monotonic_nanoseconds());
    for (;;) {
        int signal = signal_wait(handled, next_restart_time());
        if (signal == SIGNAL_TERMINATE) system_shutdown();
        uint64_t now = monotonic_nanoseconds();
        children_reap(now);
        services_restart_due(now);
        services_start_ready(now);
    }
}
