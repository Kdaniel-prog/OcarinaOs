/* Users, permissions and processes test (glibc -static, run by the step-6 autostart as root): init, credentials, file permissions. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <sys/auxv.h>
#include <sys/fsuid.h>
#include <sys/resource.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define COMPOSITOR_PID_FILE      "/run/ocarina/compositor.pid"
#define SETUID_COPY              "/tmp/setuid-test"
#define TEST_USER                1000
#define CAPABILITY_VERSION_3     0x20080522
#define CAPABILITY_KILL          5
#define CAPABILITY_SETUID        7
#define CAPABILITY_SYS_ADMIN     21
#define REBOOT_MAGIC             0xfee1dead
#define REBOOT_MAGIC_SECOND      672274793
#define REBOOT_CAD_OFF           0
#define RESTART_LIMIT_MILLISECONDS 2000
#define POLL_MILLISECONDS        50

static char failure_detail[128];

static int failed(const char *what) {
    snprintf(failure_detail, sizeof(failure_detail), "%s (errno %d)", what, errno);
    return 0;
}

static void report(const char *area, int passed) {
    if (passed) printf("OCARINA-ABI-%s-OK\n", area);
    else printf("OCARINA-ABI-%s-FAIL: %s\n", area, failure_detail);
    fflush(stdout);
}

static void sleep_milliseconds(long milliseconds) {
    struct timespec duration = { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    nanosleep(&duration, NULL);
}

static int child_status(pid_t child) {
    int status = 0;
    if (waitpid(child, &status, 0) != child) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* ── PROC-1: init ──────────────────────────────────────────────────────── */

/* The grandchild outlives its parent and reports getppid() through the pipe once the parent is gone. */
static int orphan_parent_after_exit(void) {
    int report_pipe[2], hold_pipe[2];
    if (pipe(report_pipe) < 0 || pipe(hold_pipe) < 0) return -1;
    pid_t middle = fork();
    if (middle == 0) {
        if (fork() == 0) {
            close(hold_pipe[1]);
            char byte;
            while (read(hold_pipe[0], &byte, 1) > 0) {}   /* EOF: the middle process has exited */
            int parent = getppid();
            if (write(report_pipe[1], &parent, sizeof(parent)) != sizeof(parent)) _exit(1);
            _exit(0);
        }
        _exit(0);
    }
    close(hold_pipe[0]);
    close(hold_pipe[1]);
    close(report_pipe[1]);
    child_status(middle);
    int parent = -1;
    if (read(report_pipe[0], &parent, sizeof(parent)) != sizeof(parent)) parent = -1;
    close(report_pipe[0]);
    return parent;
}

static int subreaper_adopts_orphan(void) {
    int value = -1;
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) < 0 || prctl(PR_GET_CHILD_SUBREAPER, &value) < 0 || value != 1)
        return failed("PR_SET/GET_CHILD_SUBREAPER");
    int report_pipe[2];
    if (pipe(report_pipe) < 0) return failed("pipe");
    pid_t self = getpid();
    pid_t middle = fork();
    if (middle == 0) {
        pid_t grandchild = fork();
        if (grandchild == 0) { sleep_milliseconds(200); _exit(getppid() == self ? 0 : 7); }
        if (write(report_pipe[1], &grandchild, sizeof(grandchild)) != sizeof(grandchild)) _exit(1);
        _exit(0);
    }
    pid_t grandchild = -1;
    close(report_pipe[1]);
    if (read(report_pipe[0], &grandchild, sizeof(grandchild)) != sizeof(grandchild)) return failed("grandchild pid");
    close(report_pipe[0]);
    child_status(middle);
    int adopted = child_status(grandchild) == 0;
    prctl(PR_SET_CHILD_SUBREAPER, 0);
    return adopted ? 1 : failed("orphaned grandchild not adopted by the subreaper");
}

static pid_t read_pid_file(const char *path) {
    char text[16] = { 0 };
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) return -1;
    ssize_t length = read(descriptor, text, sizeof(text) - 1);
    close(descriptor);
    return length > 0 ? (pid_t)atoi(text) : -1;
}

static int compositor_restarted(void) {
    pid_t old = read_pid_file(COMPOSITOR_PID_FILE);
    if (old <= 1 || kill(old, SIGKILL) < 0) return failed("compositor pid file");
    for (int waited = 0; waited <= RESTART_LIMIT_MILLISECONDS; waited += POLL_MILLISECONDS) {
        pid_t current = read_pid_file(COMPOSITOR_PID_FILE);
        if (current > 1 && current != old && kill(current, 0) == 0) return 1;
        sleep_milliseconds(POLL_MILLISECONDS);
    }
    return failed("compositor not restarted within 2 s");
}

static int init_checks(void) {
    struct stat status;
    if (stat("/tmp", &status) < 0 || (status.st_mode & 07777) != 01777) return failed("/tmp is not 1777");
    if (kill(1, SIGKILL) != 0 || kill(1, SIGSTOP) != 0) return failed("kill(1) from root");
    sleep_milliseconds(50);
    if (kill(1, 0) != 0) return failed("init died from SIGKILL");
    if (orphan_parent_after_exit() != 1) return failed("orphan not reparented to init");
    if (!subreaper_adopts_orphan()) return 0;
    if (kill(-1, 0) != 0) return failed("kill(-1, 0)");
    if (syscall(SYS_reboot, 0, 0, RB_POWER_OFF, 0) != -1 || errno != EINVAL) return failed("reboot with a bad magic");
    return compositor_restarted();
}

/* ── SEC-8: credentials ────────────────────────────────────────────────── */

typedef struct { unsigned version; int pid; } capability_header_t;
typedef struct { unsigned effective, permitted, inheritable; } capability_data_t;

static int capabilities_get(capability_data_t data[2]) {
    capability_header_t header = { CAPABILITY_VERSION_3, 0 };
    return (int)syscall(SYS_capget, &header, data);
}

static int effective_has(int capability) {
    capability_data_t data[2] = { 0 };
    return capabilities_get(data) == 0 && (data[capability / 32].effective >> (capability % 32)) & 1;
}

static int permitted_empty(void) {
    capability_data_t data[2] = { 0 };
    return capabilities_get(data) == 0 && !data[0].permitted && !data[1].permitted && !data[0].effective && !data[1].effective;
}

static int ids_are(uid_t real, uid_t effective, uid_t saved) {
    uid_t r, e, s;
    return getresuid(&r, &e, &s) == 0 && r == real && e == effective && s == saved;
}

static int fails_with(long result, int error) { return result == -1 && errno == error; }

/* Exit status of a forked check: 0 passed, otherwise the number of the failed step. */
static int run_child(int (*check)(void)) {
    pid_t child = fork();
    if (child == 0) _exit(check());
    return child_status(child);
}

static int dropped_root_checks(void) {
    gid_t groups[3] = { 100, 5, 50 }, read_back[3] = { 0 };
    if (setgroups(3, groups) != 0 || getgroups(3, read_back) != 3) return 1;
    if (read_back[0] != 5 || read_back[1] != 50 || read_back[2] != 100 || getgroups(1, read_back) != -1) return 2;
    if (setresgid(TEST_USER, TEST_USER, TEST_USER) != 0 || setresuid(TEST_USER, TEST_USER, TEST_USER) != 0) return 3;
    if (!ids_are(TEST_USER, TEST_USER, TEST_USER) || !permitted_empty()) return 4;
    if (!fails_with(setuid(0), EPERM) || !fails_with(setreuid(-1, 0), EPERM) || !fails_with(setresuid(0, -1, -1), EPERM)) return 5;
    if (!fails_with(setgid(0), EPERM) || !fails_with(setgroups(0, NULL), EPERM)) return 6;
    pid_t parent = getppid();
    if (!fails_with(kill(1, 0), EPERM) || !fails_with(kill(parent, 0), EPERM) || kill(-1, 0) != 0) return 7;
    if (!fails_with(setpriority(PRIO_PROCESS, 0, -5), EACCES) || !fails_with(setpriority(PRIO_PROCESS, parent, 5), EPERM)) return 8;
    struct rlimit limit;
    if (!fails_with(prlimit(parent, RLIMIT_NOFILE, NULL, &limit), EPERM)) return 9;
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(0, &cpus);
    if (!fails_with(sched_setaffinity(parent, sizeof(cpus), &cpus), EPERM)) return 10;
    if (!fails_with(syscall(SYS_reboot, REBOOT_MAGIC, REBOOT_MAGIC_SECOND, REBOOT_CAD_OFF, 0), EPERM)) return 11;
    if (setfsuid(0) != TEST_USER || setfsuid(-1) != TEST_USER) return 12;
    return 0;
}

static int saved_root_checks(void) {
    if (setresuid(TEST_USER, TEST_USER, 0) != 0 || !ids_are(TEST_USER, TEST_USER, 0)) return 1;
    if (effective_has(CAPABILITY_SETUID)) return 2;
    if (seteuid(0) != 0 || !ids_are(TEST_USER, 0, 0) || !effective_has(CAPABILITY_SETUID)) return 3;
    return 0;
}

static int keep_capabilities_checks(void) {
    if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 || prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) != 1) return 1;
    if (setresuid(TEST_USER, TEST_USER, TEST_USER) != 0 || effective_has(CAPABILITY_KILL)) return 2;
    capability_header_t header = { CAPABILITY_VERSION_3, 0 };
    capability_data_t data[2] = { 0 };
    if (capabilities_get(data) != 0 || !(data[0].permitted & (1U << CAPABILITY_KILL))) return 3;
    data[0].effective = 1U << CAPABILITY_KILL;
    if (syscall(SYS_capset, &header, data) != 0 || !effective_has(CAPABILITY_KILL)) return 4;
    if (kill(1, 0) != 0) return 5;
    data[0].permitted = data[1].permitted = data[0].effective = 0;
    if (syscall(SYS_capset, &header, data) != 0) return 6;
    data[0].permitted = 1U << CAPABILITY_KILL;
    if (!fails_with(syscall(SYS_capset, &header, data), EPERM)) return 7;
    return 0;
}

static int capability_interface_checks(void) {
    capability_header_t header = { 0, 0 };
    capability_data_t data[2];
    if (!fails_with(syscall(SYS_capget, &header, data), EINVAL) || header.version != CAPABILITY_VERSION_3) return 1;
    if (syscall(SYS_capget, &header, NULL) != 0) return 2;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) return 3;
    if (!fails_with(prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0), EINVAL)) return 4;
    if (prctl(PR_CAPBSET_READ, CAPABILITY_SYS_ADMIN, 0, 0, 0) != 1 || prctl(PR_CAPBSET_DROP, CAPABILITY_SYS_ADMIN, 0, 0, 0) != 0) return 5;
    if (prctl(PR_CAPBSET_READ, CAPABILITY_SYS_ADMIN, 0, 0, 0) != 0 || !fails_with(prctl(PR_CAPBSET_READ, 99, 0, 0, 0), EINVAL)) return 6;
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, CAPABILITY_KILL, 0, 0) != 0) return 7;
    return 0;
}

static const char *test_program;

/* After the bounding set lost CAP_SYS_ADMIN, a root exec gets every capability but that one, and no AT_SECURE. */
static int exec_after_bounding_drop(void) {
    if (prctl(PR_CAPBSET_DROP, CAPABILITY_SYS_ADMIN, 0, 0, 0) != 0) return 1;
    execl(test_program, test_program, "root-exec-child", (char *)NULL);
    return 2;
}

static int root_exec_child(void) {
    if (effective_has(CAPABILITY_SYS_ADMIN) || !effective_has(CAPABILITY_KILL)) return 3;
    return getauxval(AT_SECURE) == 0 && getauxval(AT_UID) == 0 ? 0 : 4;
}

/* A set-user-ID root copy run by uid 1000: euid 0, saved 0, AT_SECURE and the AT_*ID values. */
static int exec_setuid_copy(void) {
    if (setresgid(TEST_USER, TEST_USER, TEST_USER) != 0 || setresuid(TEST_USER, TEST_USER, TEST_USER) != 0) return 1;
    execl(SETUID_COPY, SETUID_COPY, "setuid-child", (char *)NULL);
    return 2;
}

static int setuid_child(void) {
    if (!ids_are(TEST_USER, 0, 0) || !effective_has(CAPABILITY_SETUID)) return 3;
    if (getauxval(AT_SECURE) != 1 || getauxval(AT_UID) != TEST_USER || getauxval(AT_EUID) != 0) return 4;
    return 0;
}

/* With no_new_privs the set-user-ID bit is ignored. */
static int exec_setuid_without_new_privileges(void) {
    if (setresuid(TEST_USER, TEST_USER, TEST_USER) != 0 || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return 1;
    execl(SETUID_COPY, SETUID_COPY, "no-new-privileges-child", (char *)NULL);
    return 2;
}

static int no_new_privileges_child(void) {
    return ids_are(TEST_USER, TEST_USER, TEST_USER) && getauxval(AT_SECURE) == 0 && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1 ? 0 : 3;
}

static int copy_file(const char *from, const char *to) {
    int source = open(from, O_RDONLY), destination = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    char buffer[65536];
    ssize_t length;
    while (source >= 0 && destination >= 0 && (length = read(source, buffer, sizeof(buffer))) > 0)
        if (write(destination, buffer, (size_t)length) != length) length = -1;
    int result = source >= 0 && destination >= 0 ? 0 : -1;
    close(source);
    close(destination);
    return result;
}

static int credential_checks(void) {
    int status;
    if ((status = run_child(dropped_root_checks)) != 0) { errno = status; return failed("setuid(1000) drops root"); }
    if ((status = run_child(saved_root_checks)) != 0) { errno = status; return failed("saved set-user-ID 0"); }
    if ((status = run_child(keep_capabilities_checks)) != 0) { errno = status; return failed("PR_SET_KEEPCAPS and capset"); }
    if ((status = run_child(capability_interface_checks)) != 0) { errno = status; return failed("capget, no_new_privs, bounding set"); }
    if ((status = run_child(exec_after_bounding_drop)) != 0) { errno = status; return failed("exec after PR_CAPBSET_DROP"); }
    if (copy_file(test_program, SETUID_COPY) != 0 || chown(SETUID_COPY, 0, 0) != 0 || chmod(SETUID_COPY, 04755) != 0)
        return failed("set-user-ID copy");
    if ((status = run_child(exec_setuid_copy)) != 0) { errno = status; return failed("set-user-ID exec"); }
    if ((status = run_child(exec_setuid_without_new_privileges)) != 0) { errno = status; return failed("set-user-ID exec with no_new_privs"); }
    unlink(SETUID_COPY);
    return 1;
}

int main(int argc, char **argv) {
    test_program = argv[0];
    if (argc > 1 && strcmp(argv[1], "root-exec-child") == 0) return root_exec_child();
    if (argc > 1 && strcmp(argv[1], "setuid-child") == 0) return setuid_child();
    if (argc > 1 && strcmp(argv[1], "no-new-privileges-child") == 0) return no_new_privileges_child();
    report("INIT", init_checks());
    report("CREDENTIALS", credential_checks());
    return 0;
}
