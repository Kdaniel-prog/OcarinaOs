/* Users, permissions and processes test (glibc -static, run by the step-6 autostart as root): init, credentials, file permissions. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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
            write(report_pipe[1], &parent, sizeof(parent));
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
        write(report_pipe[1], &grandchild, sizeof(grandchild));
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

int main(void) {
    report("INIT", init_checks());
    return 0;
}
