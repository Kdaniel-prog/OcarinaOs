/* Process management ABI test (glibc -static, run by the step-6 autostart as root): accounting, /proc, job control, ptys, namespaces. See docs/linux-abi.md. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DETAIL_LENGTH            160
#define BURN_NANOSECONDS         200000000L
#define BURN_CHECK_INTERVAL      200000
#define NANOSECONDS_PER_SECOND   1000000000L
#define MICROSECONDS_PER_SECOND  1000000L
#define SYSTEM_CALL_ROUNDS       300000
#define TOUCHED_PAGES            256
#define PAGE_SIZE                4096
#define RESIDENT_MEGABYTES       8
#define KILOBYTES_PER_MEGABYTE   1024
#define CHILD_BURN_NANOSECONDS   100000000L
#define MINIMUM_SHARE_PERCENT    60
#define FILE_CAPACITY            16384
#define PATH_CAPACITY            128
#define UNPRIVILEGED_USER        1000

static char detail[DETAIL_LENGTH];

static void report(const char *area, int passed) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static int fail(const char *format, long first, long second) {
    snprintf(detail, sizeof(detail), format, first, second);
    return 0;
}

static long now_nanoseconds(clockid_t clock) {
    struct timespec time;
    clock_gettime(clock, &time);
    return time.tv_sec * NANOSECONDS_PER_SECOND + time.tv_nsec;
}

/* Computes until the process used that much CPU; the clock is read rarely, so almost all of it is user mode. */
static void burn(long nanoseconds) {
    long end = now_nanoseconds(CLOCK_PROCESS_CPUTIME_ID) + nanoseconds;
    volatile unsigned long sink = 0;
    do {
        for (int round = 0; round < BURN_CHECK_INTERVAL; round++) sink += (unsigned long)round * 3;
    } while (now_nanoseconds(CLOCK_PROCESS_CPUTIME_ID) < end);
}

static long microseconds(struct timeval time) { return time.tv_sec * MICROSECONDS_PER_SECOND + time.tv_usec; }

/* ── getrusage, times and wait4 rusage ───────────────────────────────── */

static int own_time_checks(void) {
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    burn(BURN_NANOSECONDS);
    getrusage(RUSAGE_SELF, &after);
    long user = microseconds(after.ru_utime) - microseconds(before.ru_utime);
    if (user < BURN_NANOSECONDS / 1000 * MINIMUM_SHARE_PERCENT / 100) return fail("computing 200 ms added only %ld us of user time (%ld)", user, 0);
    for (int round = 0; round < SYSTEM_CALL_ROUNDS; round++) getppid();
    struct rusage after_calls;
    getrusage(RUSAGE_SELF, &after_calls);
    if (microseconds(after_calls.ru_stime) <= microseconds(after.ru_stime)) return fail("%ld system calls added no system time (%ld)", SYSTEM_CALL_ROUNDS, 0);
    long cpu = now_nanoseconds(CLOCK_PROCESS_CPUTIME_ID) / 1000;
    long total = microseconds(after_calls.ru_utime) + microseconds(after_calls.ru_stime);
    long difference = cpu > total ? cpu - total : total - cpu;
    if (difference > cpu / 10 + 20000) return fail("user + system %ld us differs from the CPU clock %ld us", total, cpu);
    struct tms ticks;
    clock_t elapsed = times(&ticks);
    if (elapsed == (clock_t)-1 || ticks.tms_utime < BURN_NANOSECONDS / 10000000L / 2) return fail("times: utime %ld ticks, return %ld", (long)ticks.tms_utime, (long)elapsed);
    return 1;
}

static int child_checks(void) {
    pid_t child = fork();
    if (child == 0) { burn(CHILD_BURN_NANOSECONDS); _exit(0); }
    int status;
    struct rusage usage;
    if (wait4(child, &status, 0, &usage) != child) return fail("wait4 failed (%ld)", errno, 0);
    if (microseconds(usage.ru_utime) < CHILD_BURN_NANOSECONDS / 1000 * MINIMUM_SHARE_PERCENT / 100) return fail("wait4 rusage: child user time %ld us (%ld)", microseconds(usage.ru_utime), 0);
    struct rusage children;
    getrusage(RUSAGE_CHILDREN, &children);
    if (microseconds(children.ru_utime) < microseconds(usage.ru_utime)) return fail("RUSAGE_CHILDREN %ld us below the reaped child's %ld us", microseconds(children.ru_utime), microseconds(usage.ru_utime));
    struct tms ticks;
    times(&ticks);
    if (ticks.tms_cutime < CHILD_BURN_NANOSECONDS / 10000000L / 2) return fail("times: cutime %ld ticks (%ld)", (long)ticks.tms_cutime, 0);
    return 1;
}

static int memory_checks(void) {
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    char *pages = mmap(NULL, TOUCHED_PAGES * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return fail("mmap failed (%ld)", errno, 0);
    for (int page = 0; page < TOUCHED_PAGES; page++) pages[page * PAGE_SIZE] = 1;
    getrusage(RUSAGE_SELF, &after);
    if (after.ru_minflt - before.ru_minflt < TOUCHED_PAGES) return fail("touching %ld fresh pages added %ld minor faults", TOUCHED_PAGES, after.ru_minflt - before.ru_minflt);
    long megabytes = RESIDENT_MEGABYTES * 256L;
    char *large = mmap(NULL, megabytes * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (large == MAP_FAILED) return fail("mmap of %ld MiB failed (%ld)", RESIDENT_MEGABYTES, errno);
    for (long page = 0; page < megabytes; page++) large[page * PAGE_SIZE] = 1;
    getrusage(RUSAGE_SELF, &after);
    if (after.ru_maxrss < RESIDENT_MEGABYTES * KILOBYTES_PER_MEGABYTE) return fail("ru_maxrss %ld kB after touching %ld MiB", after.ru_maxrss, RESIDENT_MEGABYTES);
    munmap(large, megabytes * PAGE_SIZE);
    struct rusage released;
    getrusage(RUSAGE_SELF, &released);
    if (released.ru_maxrss < after.ru_maxrss) return fail("ru_maxrss fell from %ld to %ld kB after munmap", after.ru_maxrss, released.ru_maxrss);
    return 1;
}

static int switch_checks(void) {
    struct rusage before, after;
    getrusage(RUSAGE_THREAD, &before);
    for (int round = 0; round < 5; round++) usleep(2000);
    getrusage(RUSAGE_THREAD, &after);
    if (after.ru_nvcsw - before.ru_nvcsw < 5) return fail("five sleeps added %ld voluntary switches (%ld)", after.ru_nvcsw - before.ru_nvcsw, 0);
    return 1;
}

static int accounting_checks(void) {
    return own_time_checks() && child_checks() && memory_checks() && switch_checks();
}

/* ── /proc/<pid> ─────────────────────────────────────────────────────── */

static char content[FILE_CAPACITY];

static ssize_t read_file(const char *path) {
    int file = open(path, O_RDONLY);
    if (file < 0) return -1;
    ssize_t total = 0, count;
    while (total < (ssize_t)sizeof(content) - 1 && (count = read(file, content + total, sizeof(content) - 1 - (size_t)total)) > 0) total += count;
    close(file);
    content[total < 0 ? 0 : total] = '\0';
    return total;
}

static int read_process_file(pid_t pid, const char *name) {
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
    return read_file(path) >= 0;
}

static int proc_link_checks(const char *program) {
    char target[PATH_CAPACITY], expected[PATH_CAPACITY];
    ssize_t length = readlink("/proc/self", target, sizeof(target) - 1);
    snprintf(expected, sizeof(expected), "%d", getpid());
    if (length < 0) return fail("readlink /proc/self failed (%ld)", errno, 0);
    target[length] = '\0';
    if (strcmp(target, expected) != 0) return fail("/proc/self points to a different pid than %ld (%ld)", getpid(), 0);
    length = readlink("/proc/self/exe", target, sizeof(target) - 1);
    if (length <= 0) return fail("readlink /proc/self/exe failed (%ld)", errno, 0);
    target[length] = '\0';
    if (!strstr(target, program)) return fail("/proc/self/exe is not the program (%ld)", length, 0);
    char directory[PATH_CAPACITY];
    if (!getcwd(directory, sizeof(directory))) return fail("getcwd failed (%ld)", errno, 0);
    length = readlink("/proc/self/cwd", target, sizeof(target) - 1);
    if (length < 0 || (target[length] = '\0', strcmp(target, directory) != 0)) return fail("/proc/self/cwd differs from getcwd (%ld)", length, 0);
    return 1;
}

static int proc_stat_checks(void) {
    if (read_file("/proc/self/stat") <= 0) return fail("/proc/self/stat unreadable (%ld)", errno, 0);
    int pid, parent;
    char name[32], state;
    if (sscanf(content, "%d (%31[^)]) %c %d", &pid, name, &state, &parent) != 4) return fail("/proc/self/stat does not parse (%ld)", 0, 0);
    if (pid != getpid() || parent != getppid() || state != 'R') return fail("stat: pid %ld, state %ld", pid, state);
    if (strcmp(name, "process_abi_tes") != 0) return fail("stat: comm is not the program name (%ld)", 0, 0);
    char *after_name = strrchr(content, ')') + 2;
    unsigned long values[44];
    char skip_state;
    int skip[4];
    if (sscanf(after_name, "%c %d %d %d %d %d %lu %lu %lu %lu %lu %lu %lu", &skip_state, &skip[0], &skip[1], &skip[2], &skip[3], &skip[0],
               &values[0], &values[1], &values[2], &values[3], &values[4], &values[5], &values[6]) != 13)
        return fail("stat fields do not parse (%ld)", 0, 0);
    if (values[1] == 0) return fail("stat: no minor faults (%ld)", 0, 0);
    return 1;
}

static int proc_status_checks(void) {
    if (read_file("/proc/self/status") <= 0) return fail("/proc/self/status unreadable (%ld)", errno, 0);
    int pid = 0, threads = 0;
    unsigned user = 99, resident = 0;
    char *line = strstr(content, "\nPid:");
    if (!line || sscanf(line, "\nPid:\t%d", &pid) != 1 || pid != getpid()) return fail("status Pid line (%ld)", pid, 0);
    line = strstr(content, "\nThreads:");
    if (!line || sscanf(line, "\nThreads:\t%d", &threads) != 1 || threads != 1) return fail("status Threads: %ld", threads, 0);
    line = strstr(content, "\nUid:");
    if (!line || sscanf(line, "\nUid:\t%u", &user) != 1 || user != getuid()) return fail("status Uid: %ld", user, 0);
    line = strstr(content, "\nVmRSS:");
    if (!line || sscanf(line, "\nVmRSS:\t%u", &resident) != 1 || resident == 0) return fail("status VmRSS: %ld", resident, 0);
    if (!strstr(content, "\nState:\tR (running)") || !strstr(content, "\nCapEff:")) return fail("status State or CapEff line missing (%ld)", 0, 0);
    if (read_file("/proc/self/statm") <= 0 || atol(content) <= 0) return fail("statm unreadable (%ld)", errno, 0);
    return 1;
}

static int proc_command_checks(char *program) {
    ssize_t length = read_file("/proc/self/cmdline");
    if (length != (ssize_t)strlen(program) + 1 || strcmp(content, program) != 0) return fail("cmdline is %ld bytes, expected one argument (%ld)", length, 0);
    ssize_t environment_length = read_file("/proc/self/environ");
    if (environment_length <= 0 || !strchr(content, '=') || content[environment_length - 1] != '\0') return fail("environ is %ld bytes without NAME=value strings (first byte %ld)", environment_length, content[0]);
    int file = open("/proc/self/comm", O_WRONLY);
    if (file < 0 || write(file, "renamed\n", 8) != 8) return fail("write /proc/self/comm failed (%ld)", errno, 0);
    close(file);
    char name[16] = { 0 };
    prctl(PR_GET_NAME, name);
    if (strcmp(name, "renamed") != 0) return fail("comm after the write is not renamed (%ld)", 0, 0);
    prctl(PR_SET_NAME, "process_abi_test");
    if (read_file("/proc/self/comm") <= 0 || strcmp(content, "process_abi_tes\n") != 0) return fail("comm read back (%ld)", 0, 0);
    if (read_file("/proc/self/limits") <= 0 || !strstr(content, "Max open files")) return fail("limits file has no open files line (%ld)", 0, 0);
    return 1;
}

static int proc_maps_checks(void) {
    static int marker;
    char *region = mmap(NULL, 3 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED) return fail("mmap failed (%ld)", errno, 0);
    int found_region = 0, found_program = 0, found_stack = 0, found_marker = 0;
    if (read_file("/proc/self/maps") <= 0) return fail("/proc/self/maps unreadable (%ld)", errno, 0);
    for (char *line = content; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        unsigned long start, end;
        char permissions[5];
        if (sscanf(line, "%lx-%lx %4s", &start, &end, permissions) != 3) continue;
        if (start <= (unsigned long)region && end >= (unsigned long)region + 3 * PAGE_SIZE && strcmp(permissions, "rw-p") == 0) found_region = 1;
        if ((unsigned long)&marker >= start && (unsigned long)&marker < end && strstr(line, "process_abi_test")) found_marker = 1;
        if (strstr(line, "[stack]")) found_stack = 1;
        if (strstr(line, "process_abi_test") && permissions[2] == 'x') found_program = 1;
    }
    munmap(region, 3 * PAGE_SIZE);
    if (!found_region) return fail("maps lacks the new rw-p mapping (%ld)", 0, 0);
    if (!found_program || !found_marker) return fail("maps lacks the program's text or data (%ld, %ld)", found_program, found_marker);
    return found_stack ? 1 : fail("maps lacks [stack] (%ld)", 0, 0);
}

static int directory_has(const char *path, const char *name) {
    DIR *directory = opendir(path);
    if (!directory) return 0;
    int found = 0;
    for (struct dirent *entry; (entry = readdir(directory));) found |= strcmp(entry->d_name, name) == 0;
    closedir(directory);
    return found;
}

static void *wait_for_exit(void *argument) {
    int *release = argument;
    while (!*release) usleep(1000);
    return NULL;
}

static int proc_directory_checks(void) {
    char number[16], path[PATH_CAPACITY], target[PATH_CAPACITY];
    snprintf(number, sizeof(number), "%d", getpid());
    if (!directory_has("/proc", number) || !directory_has("/proc", "self") || !directory_has("/proc", "1")) return fail("/proc does not list this process, self and 1 (%ld)", 0, 0);
    int pipes[2];
    if (pipe(pipes) < 0) return fail("pipe failed (%ld)", errno, 0);
    snprintf(number, sizeof(number), "%d", pipes[0]);
    if (!directory_has("/proc/self/fd", number)) return fail("/proc/self/fd lacks descriptor %ld (%ld)", pipes[0], 0);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", pipes[1]);
    ssize_t length = readlink(path, target, sizeof(target) - 1);
    if (length < 5 || strncmp(target, "pipe:", 5) != 0) return fail("fd link of a pipe is not pipe:[..] (%ld)", length, 0);
    int file = open("/proc/self/stat", O_RDONLY);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", file);
    length = readlink(path, target, sizeof(target) - 1);
    if (length < 0 || (target[length] = '\0', strcmp(target, "/proc/self/stat") != 0 && strstr(target, "/stat") == NULL)) return fail("fd link of a file (%ld)", length, 0);
    close(file);
    close(pipes[0]);
    close(pipes[1]);
    volatile int release = 0;
    pthread_t thread;
    pthread_create(&thread, NULL, wait_for_exit, (void *)&release);
    snprintf(path, sizeof(path), "/proc/self/task");
    int count = 0;
    DIR *tasks = opendir(path);
    for (struct dirent *entry; tasks && (entry = readdir(tasks));) count += entry->d_name[0] >= '0' && entry->d_name[0] <= '9';
    if (tasks) closedir(tasks);
    char thread_path[PATH_CAPACITY];
    snprintf(thread_path, sizeof(thread_path), "/proc/self/task/%d/stat", getpid());
    int main_thread = read_file(thread_path) > 0;
    release = 1;
    pthread_join(thread, NULL);
    if (count != 2 || !main_thread) return fail("/proc/self/task lists %ld entries (main thread readable: %ld)", count, main_thread);
    return 1;
}

static int proc_child_checks(void) {
    pid_t child = fork();
    if (child == 0) _exit(0);
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "/proc/%d", child);
    usleep(50000);
    if (read_process_file(child, "stat") && (strchr(content, ')') == NULL || strstr(strchr(content, ')'), " Z ") == NULL)) return fail("a child that exited is not a zombie in stat (%ld)", 0, 0);
    int status;
    waitpid(child, &status, 0);
    if (access(path, F_OK) == 0 || errno != ENOENT) return fail("/proc/%ld still exists after wait (%ld)", child, errno);
    return 1;
}

static int proc_permission_checks(void) {
    pid_t child = fork();
    if (child == 0) {
        if (setgid(UNPRIVILEGED_USER) != 0 || setuid(UNPRIVILEGED_USER) != 0) _exit(10);
        char target[PATH_CAPACITY];
        if (!read_process_file(1, "status") || !read_process_file(1, "stat") || !read_process_file(1, "cmdline")) _exit(11);
        if (read_process_file(1, "environ") || errno != EACCES) _exit(12);
        if (read_process_file(1, "maps") || errno != EACCES) _exit(13);
        if (readlink("/proc/1/exe", target, sizeof(target)) >= 0 || errno != EACCES) _exit(14);
        if (opendir("/proc/1/fd") != NULL || errno != EACCES) _exit(15);
        if (!read_process_file(getpid(), "environ") || !read_process_file(getpid(), "maps")) _exit(16);
        _exit(0);
    }
    int status;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 1 : fail("unprivileged /proc access check %ld failed (status %ld)", WEXITSTATUS(status), status);
}

/* ── Job control: stop, continue, waiting for both, orphaned process groups ── */

static volatile sig_atomic_t last_child_code, last_child_status;

static void child_state_handler(int signal, siginfo_t *information, void *context) {
    (void)signal; (void)context;
    last_child_code = information->si_code;
    last_child_status = information->si_status;
}

static void *count_in_thread(void *argument) {
    volatile unsigned long *counter = argument;
    for (;;) (*counter)++;
    return NULL;
}

/* Counts in two threads until killed, so a stop has to reach a thread that is running on its own. */
static pid_t start_counting_child(volatile unsigned long *counters) {
    pid_t child = fork();
    if (child != 0) return child;
    pthread_t thread;
    pthread_create(&thread, NULL, count_in_thread, (void *)&counters[1]);
    for (;;) counters[0]++;
}

static int process_state(pid_t pid) {
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    if (read_file(path) <= 0) return -1;
    return strrchr(content, ')')[2];
}

static int stop_and_continue_checks(void) {
    volatile unsigned long *counters = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    struct sigaction action = { .sa_sigaction = child_state_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
    sigaction(SIGCHLD, &action, NULL);
    pid_t child = start_counting_child(counters);
    usleep(50000);
    int status;
    kill(child, SIGSTOP);
    if (waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP) return fail("waitpid WUNTRACED: status %ld (%ld)", status, 0);
    siginfo_t information = { 0 };
    for (int attempt = 0; attempt < 100 && last_child_code != CLD_STOPPED; attempt++) usleep(10000);
    if (last_child_code != CLD_STOPPED || last_child_status != SIGSTOP) return fail("SIGCHLD code %ld status %ld, expected CLD_STOPPED and SIGSTOP", last_child_code, last_child_status);
    if (process_state(child) != 'T') return fail("/proc state of a stopped child is %ld, expected T (%ld)", process_state(child), 0);
    unsigned long frozen[2] = { counters[0], counters[1] };
    usleep(100000);
    if (counters[0] != frozen[0] || counters[1] != frozen[1]) return fail("a thread kept running while the process was stopped (%ld, %ld)", (long)(counters[0] - frozen[0]), (long)(counters[1] - frozen[1]));
    if (waitid(P_PID, (id_t)child, &information, WSTOPPED | WNOHANG) != 0 || information.si_pid != 0) return fail("a stop was reported twice (pid %ld, %ld)", information.si_pid, 0);
    kill(child, SIGCONT);
    if (waitpid(child, &status, WCONTINUED) != child || !WIFCONTINUED(status)) return fail("waitpid WCONTINUED: status %ld (%ld)", status, 0);
    for (int attempt = 0; attempt < 100 && last_child_code != CLD_CONTINUED; attempt++) usleep(10000);
    if (last_child_code != CLD_CONTINUED) return fail("SIGCHLD code %ld, expected CLD_CONTINUED (%ld)", last_child_code, 0);
    usleep(100000);
    if (counters[0] == frozen[0] || counters[1] == frozen[1]) return fail("a thread did not run again after SIGCONT (%ld, %ld)", (long)(counters[0] - frozen[0]), (long)(counters[1] - frozen[1]));
    kill(child, SIGSTOP);
    waitpid(child, &status, WUNTRACED);
    kill(child, SIGKILL);
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) return fail("SIGKILL of a stopped child: status %ld (%ld)", status, 0);
    signal(SIGCHLD, SIG_DFL);
    munmap((void *)counters, PAGE_SIZE);
    return 1;
}

static int pipe_text_arrived(int descriptor, char expected) {
    struct pollfd watch = { .fd = descriptor, .events = POLLIN };
    char received = 0;
    return poll(&watch, 1, 3000) == 1 && read(descriptor, &received, 1) == 1 && received == expected;
}

static volatile sig_atomic_t hangup_received;

static void hangup_handler(int signal) { (void)signal; hangup_received = 1; }

static void send_byte(int descriptor, char value) {
    if (write(descriptor, &value, 1) != 1) _exit(1);
}

/* A job in its own group below a session leader stops on SIGTSTP; when the leader exits the group is orphaned
   with a stopped member, so POSIX sends it SIGHUP and SIGCONT. */
static int orphaned_group_checks(void) {
    int notify[2], report[2];
    if (pipe(notify) < 0 || pipe(report) < 0) return fail("pipe failed (%ld)", errno, 0);
    pid_t leader = fork();
    if (leader == 0) {
        setsid();
        pid_t job = fork();
        if (job == 0) {
            setpgid(0, 0);
            struct sigaction action = { .sa_handler = hangup_handler };
            sigaction(SIGHUP, &action, NULL);
            raise(SIGTSTP);
            send_byte(notify[1], 'C');
            while (!hangup_received) pause();
            send_byte(notify[1], 'H');
            _exit(0);
        }
        int status;
        waitpid(job, &status, WUNTRACED);
        send_byte(report[1], WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP ? 'S' : 'F');
        _exit(0);
    }
    int ok = pipe_text_arrived(report[0], 'S');
    int status;
    waitpid(leader, &status, 0);
    return ok && pipe_text_arrived(notify[0], 'C') && pipe_text_arrived(notify[0], 'H') ? 1
         : fail("orphaned group: stopped by SIGTSTP %ld, then continued by SIGHUP and SIGCONT (%ld)", ok, 0);
}

/* A sleeping system call interrupted by a stop restarts after SIGCONT and still ends at a later fatal signal. */
static int restart_after_stop_checks(void) {
    pid_t child = fork();
    if (child == 0) {
        struct timespec duration = { .tv_sec = 60 };
        nanosleep(&duration, NULL);
        _exit(0);
    }
    int status;
    usleep(100000);
    kill(child, SIGSTOP);
    if (waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status)) return fail("sleeping child did not stop: status %ld (%ld)", status, 0);
    kill(child, SIGCONT);
    if (waitpid(child, &status, WCONTINUED) != child || !WIFCONTINUED(status)) return fail("sleeping child did not continue: status %ld (%ld)", status, 0);
    usleep(100000);
    if (waitpid(child, &status, WNOHANG) != 0) return fail("a sleeping system call ended with the stop: status %ld (%ld)", status, 0);
    kill(child, SIGINT);
    long start = now_nanoseconds(CLOCK_MONOTONIC);
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGINT) return fail("SIGINT after a restart: status %ld (%ld)", status, 0);
    return now_nanoseconds(CLOCK_MONOTONIC) - start < 5 * NANOSECONDS_PER_SECOND ? 1 : fail("SIGINT after a restart took %ld ns (%ld)", now_nanoseconds(CLOCK_MONOTONIC) - start, 0);
}

static int job_control_checks(void) {
    return stop_and_continue_checks() && orphaned_group_checks() && restart_after_stop_checks();
}

/* ── /proc/stat, /proc/uptime and busybox ps and top ─────────────────── */

static unsigned long long statistic(const char *key) {
    char *line = strstr(content, key);
    return line ? strtoull(line + strlen(key), NULL, 10) : 0;
}

static int system_statistics_checks(void) {
    if (read_file("/proc/stat") <= 0 || strncmp(content, "cpu  ", 5) != 0) return fail("/proc/stat does not start with the cpu line (%ld)", errno, 0);
    unsigned long long user_before = strtoull(content + 5, NULL, 10), switches_before = statistic("\nctxt "), processes_before = statistic("\nprocesses ");
    burn(BURN_NANOSECONDS / 2);
    pid_t child = fork();
    if (child == 0) _exit(0);
    waitpid(child, NULL, 0);
    usleep(10000);
    if (read_file("/proc/stat") <= 0) return fail("/proc/stat unreadable the second time (%ld)", errno, 0);
    if (strtoull(content + 5, NULL, 10) <= user_before) return fail("cpu user ticks did not grow from %ld (%ld)", (long)user_before, 0);
    if (statistic("\nctxt ") <= switches_before) return fail("ctxt did not grow from %ld (%ld)", (long)switches_before, 0);
    if (statistic("\nprocesses ") <= processes_before) return fail("processes did not grow from %ld (%ld)", (long)processes_before, 0);
    if (!strstr(content, "\ncpu0 ") || statistic("\nbtime ") < 1000000000ULL || !strstr(content, "\nprocs_running ")) return fail("cpu0, btime or procs_running missing (%ld)", 0, 0);
    double uptime, idle;
    if (read_file("/proc/uptime") <= 0 || sscanf(content, "%lf %lf", &uptime, &idle) != 2) return fail("/proc/uptime does not parse (%ld)", errno, 0);
    double elapsed = (double)now_nanoseconds(CLOCK_MONOTONIC) / NANOSECONDS_PER_SECOND;
    if (uptime > elapsed + 1 || uptime < elapsed - 2 || idle < 0 || idle > uptime * 64) return fail("uptime %ld s against the monotonic clock %ld s", (long)uptime, (long)elapsed);
    return 1;
}

/* Runs busybox with arguments (no shell on the test disk) and looks for needle in its output. */
static int command_output_contains(char *const arguments[], const char *needle) {
    int output[2];
    if (pipe(output) < 0) return 0;
    pid_t child = fork();
    if (child == 0) {
        dup2(output[1], STDOUT_FILENO);
        close(output[0]);
        close(output[1]);
        execv(arguments[0], arguments);
        _exit(127);
    }
    close(output[1]);
    char text[FILE_CAPACITY];
    ssize_t total = 0, count;
    while (total < (ssize_t)sizeof(text) - 1 && (count = read(output[0], text + total, sizeof(text) - 1 - (size_t)total)) > 0) total += count;
    text[total] = '\0';
    close(output[0]);
    waitpid(child, NULL, 0);
    return strstr(text, needle) != NULL;
}

static int busybox_checks(void) {
    char own_pid[16];
    snprintf(own_pid, sizeof(own_pid), "%d", getpid());
    char *const processes[] = { "/mnt/sda/bin/busybox", "ps", NULL };
    char *const monitor[] = { "/mnt/sda/bin/busybox", "top", "-b", "-n", "1", NULL };
    if (!command_output_contains(processes, own_pid)) return fail("busybox ps does not list this process (%ld)", 0, 0);
    if (!command_output_contains(processes, "/sbin/init")) return fail("busybox ps does not list init (%ld)", 0, 0);
    if (!command_output_contains(monitor, own_pid)) return fail("busybox top does not list this process (%ld)", 0, 0);
    return 1;
}

static int proc_checks(char *program) {
    return proc_link_checks("process_abi_test") && proc_stat_checks() && proc_status_checks() && proc_command_checks(program) &&
           proc_maps_checks() && proc_directory_checks() && proc_child_checks() && proc_permission_checks() &&
           system_statistics_checks() && busybox_checks();
}

int main(int argc, char **argv) {
    (void)argc;
    report("ACCOUNTING", accounting_checks());
    report("PROC", proc_checks(argv[0]));
    report("JOBCONTROL", job_control_checks());
    return 0;
}
