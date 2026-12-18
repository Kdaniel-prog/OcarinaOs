/* Namespace ABI test (glibc -static, run by the step-6 autostart as root): /proc/<pid>/ns, nsfs, unshare, setns, clone flags, UTS and IPC. See docs/kernel/linux-abi.md. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define DETAIL_LENGTH       160
#define PATH_CAPACITY       64
#define NAME_CAPACITY       80
#define UTS_INITIAL_INODE   4026531838UL
#define IPC_INITIAL_INODE   4026531839UL
#define UNPRIVILEGED_USER   1000
#define CLONE_STACK_BYTES   65536
#define REQUIRE(step, condition) do { if (!(condition)) _exit(step); } while (0)

static char detail[DETAIL_LENGTH];

static void report(const char *area, int passed) {
    printf("OCARINA-ABI-%s-%s%s%s\n", area, passed ? "OK" : "FAIL", passed ? "" : ": ", passed ? "" : detail);
    fflush(stdout);
}

static int fail(const char *format, long first, long second) {
    snprintf(detail, sizeof(detail), format, first, second);
    return 0;
}

static int node_name_is(const char *expected) {
    struct utsname names;
    return uname(&names) == 0 && strcmp(names.nodename, expected) == 0;
}

static long inode_of(const char *kind, pid_t pid) {
    char path[PATH_CAPACITY];
    struct stat status;
    snprintf(path, sizeof(path), "/proc/%d/ns/%s", pid, kind);
    return stat(path, &status) == 0 ? (long)status.st_ino : -1;
}

/* Runs body in a child and returns its exit status: 0 for success, else the step that failed. */
static int run_child(int (*body)(void)) {
    pid_t child = fork();
    if (child == 0) _exit(body());
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

/* ── The /proc/<pid>/ns directory and nsfs files ─────────────────────── */

static int directory_checks(void) {
    DIR *directory = opendir("/proc/self/ns");
    int uts = 0, ipc = 0;
    if (!directory) return fail("/proc/self/ns does not open, errno %ld (%ld)", errno, 0);
    for (struct dirent *entry = readdir(directory); entry; entry = readdir(directory)) {
        uts |= strcmp(entry->d_name, "uts") == 0 && entry->d_type == DT_LNK;
        ipc |= strcmp(entry->d_name, "ipc") == 0 && entry->d_type == DT_LNK;
    }
    closedir(directory);
    if (!uts || !ipc) return fail("/proc/self/ns lacks a link: uts %ld, ipc %ld", uts, ipc);
    char text[NAME_CAPACITY] = { 0 };
    if (readlink("/proc/self/ns/uts", text, sizeof(text) - 1) < 0 || strcmp(text, "uts:[4026531838]") != 0) return fail("uts link is not uts:[4026531838] (%ld, %ld)", 0, 0);
    memset(text, 0, sizeof(text));
    if (readlink("/proc/self/ns/ipc", text, sizeof(text) - 1) < 0 || strcmp(text, "ipc:[4026531839]") != 0) return fail("ipc link is not ipc:[4026531839] (%ld, %ld)", 0, 0);
    if (inode_of("uts", getpid()) != (long)UTS_INITIAL_INODE || inode_of("ipc", getpid()) != (long)IPC_INITIAL_INODE) return fail("stat of the links reports other inodes (%ld, %ld)", 0, 0);
    int descriptor = open("/proc/self/ns/uts", O_RDONLY);
    struct stat status;
    if (descriptor < 0 || fstat(descriptor, &status) < 0 || !S_ISREG(status.st_mode) || status.st_ino != UTS_INITIAL_INODE) return fail("opening the uts link: errno %ld (%ld)", errno, 0);
    char name[PATH_CAPACITY];
    memset(text, 0, sizeof(text));
    snprintf(name, sizeof(name), "/proc/self/fd/%d", descriptor);
    if (readlink(name, text, sizeof(text) - 1) < 0 || strcmp(text, "uts:[4026531838]") != 0) return fail("fd link of an nsfs file is not uts:[4026531838] (%ld, %ld)", 0, 0);
    close(descriptor);
    snprintf(name, sizeof(name), "/proc/%d/task/%d/ns/uts", getpid(), getpid());
    if (access(name, F_OK) != 0) return fail("/proc/<pid>/task/<tid>/ns/uts is missing, errno %ld (%ld)", errno, 0);
    pid_t same = fork();
    if (same == 0) _exit(inode_of("uts", getpid()) == (long)UTS_INITIAL_INODE ? 0 : 1);
    int status_code;
    return waitpid(same, &status_code, 0) == same && WEXITSTATUS(status_code) == 0 ? 1 : fail("a forked child does not share the namespaces (%ld, %ld)", 0, 0);
}

/* ── UTS namespaces ──────────────────────────────────────────────────── */

static int names_body(void) {
    char domain[NAME_CAPACITY];
    REQUIRE(1, node_name_is("ocarina"));
    REQUIRE(2, sethostname("alpha", 5) == 0 && node_name_is("alpha"));
    REQUIRE(3, getdomainname(domain, sizeof(domain)) == 0 && strcmp(domain, "(none)") == 0);
    REQUIRE(4, setdomainname("example.test", 12) == 0 && getdomainname(domain, sizeof(domain)) == 0 && strcmp(domain, "example.test") == 0);
    char long_name[PATH_CAPACITY + 8];
    memset(long_name, 'x', sizeof(long_name));
    REQUIRE(5, sethostname(long_name, 65) == -1 && errno == EINVAL);
    REQUIRE(6, sethostname(long_name, 64) == 0);
    REQUIRE(7, sethostname("alpha", 5) == 0);
    return 0;
}

static int unshare_body(void) {
    long parent_inode = inode_of("uts", getpid());
    char domain[NAME_CAPACITY];
    REQUIRE(1, unshare(CLONE_NEWUTS) == 0);
    long own_inode = inode_of("uts", getpid());
    REQUIRE(2, own_inode > 0 && own_inode != parent_inode && inode_of("ipc", getpid()) == (long)IPC_INITIAL_INODE);
    REQUIRE(3, node_name_is("alpha") && getdomainname(domain, sizeof(domain)) == 0 && strcmp(domain, "example.test") == 0);
    REQUIRE(4, sethostname("beta", 4) == 0 && node_name_is("beta"));
    return 0;
}

static int setns_body(void) {
    int original = open("/proc/self/ns/uts", O_RDONLY);
    REQUIRE(1, original >= 0);
    REQUIRE(2, unshare(CLONE_NEWUTS) == 0 && sethostname("gamma", 5) == 0 && node_name_is("gamma"));
    REQUIRE(3, setns(original, CLONE_NEWIPC) == -1 && errno == EINVAL);
    REQUIRE(4, setns(original, CLONE_NEWUTS) == 0 && node_name_is("alpha"));
    REQUIRE(5, inode_of("uts", getpid()) == (long)UTS_INITIAL_INODE);
    int regular = open("/proc/self/stat", O_RDONLY);
    REQUIRE(6, setns(regular, 0) == -1 && errno == EINVAL);
    REQUIRE(7, setns(-1, 0) == -1 && errno == EBADF);
    return 0;
}

static int clone_function(void *argument) {
    long parent_uts = *(long *)argument;
    long own_uts = inode_of("uts", getpid()), own_ipc = inode_of("ipc", getpid());
    return own_uts > 0 && own_uts != parent_uts && own_ipc > 0 && own_ipc != (long)IPC_INITIAL_INODE && node_name_is("alpha") &&
           sethostname("delta", 5) == 0 ? 0 : 1;
}

static int clone_body(void) {
    long parent_uts = inode_of("uts", getpid());
    char *stack = malloc(CLONE_STACK_BYTES);
    REQUIRE(1, stack != NULL);
    pid_t child = clone(clone_function, stack + CLONE_STACK_BYTES, CLONE_NEWUTS | CLONE_NEWIPC | SIGCHLD, &parent_uts);
    REQUIRE(2, child > 0);
    int status;
    REQUIRE(3, waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    REQUIRE(4, node_name_is("alpha") && inode_of("uts", getpid()) == parent_uts);
    REQUIRE(5, clone(clone_function, stack + CLONE_STACK_BYTES, CLONE_NEWUTS | CLONE_THREAD | CLONE_VM | CLONE_SIGHAND, NULL) == -1 && errno == EINVAL);
    return 0;
}

static int visible_body(void) {
    long parent_ipc = inode_of("ipc", getpid());
    int ready_pipe[2], release_pipe[2];
    REQUIRE(1, pipe(ready_pipe) == 0 && pipe(release_pipe) == 0);
    pid_t child = fork();
    if (child == 0) {
        unshare(CLONE_NEWIPC | CLONE_NEWUTS);
        char ready = 'r';
        if (write(ready_pipe[1], &ready, 1) != 1 || read(release_pipe[0], &ready, 1) != 1) _exit(1);
        _exit(0);
    }
    char ready;
    REQUIRE(2, read(ready_pipe[0], &ready, 1) == 1);
    long child_ipc = inode_of("ipc", child), child_uts = inode_of("uts", child);
    REQUIRE(3, child_ipc > 0 && child_ipc != parent_ipc && child_uts > 0 && child_uts != (long)UTS_INITIAL_INODE);
    int descriptor = open("/proc/self/ns/uts", O_RDONLY);
    char name[PATH_CAPACITY];
    snprintf(name, sizeof(name), "/proc/%d/ns/uts", child);
    int foreign = open(name, O_RDONLY);
    REQUIRE(4, foreign >= 0 && descriptor >= 0 && setns(foreign, CLONE_NEWUTS) == 0 && inode_of("uts", getpid()) == child_uts);
    REQUIRE(5, setns(descriptor, 0) == 0 && inode_of("uts", getpid()) == (long)UTS_INITIAL_INODE);
    REQUIRE(6, write(release_pipe[1], &ready, 1) == 1);
    int status;
    REQUIRE(7, waitpid(child, &status, 0) == child && WEXITSTATUS(status) == 0);
    snprintf(name, sizeof(name), "/proc/%d/ns/uts", child);
    REQUIRE(8, access(name, F_OK) == -1 && errno == ENOENT);
    return 0;
}

static int privilege_body(void) {
    char name[PATH_CAPACITY];
    REQUIRE(1, setgid(UNPRIVILEGED_USER) == 0 && setuid(UNPRIVILEGED_USER) == 0);
    REQUIRE(2, unshare(CLONE_NEWUTS) == -1 && errno == EPERM);
    REQUIRE(3, sethostname("nobody", 6) == -1 && errno == EPERM && setdomainname("nobody", 6) == -1 && errno == EPERM);
    REQUIRE(4, unshare(CLONE_NEWIPC) == -1 && errno == EPERM);
    REQUIRE(5, syscall(56, CLONE_NEWUTS | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EPERM);
    REQUIRE(6, unshare(0x40000000) == -1 && errno == EINVAL);
    REQUIRE(7, inode_of("uts", getpid()) == (long)UTS_INITIAL_INODE);
    snprintf(name, sizeof(name), "/proc/1/ns/uts");
    REQUIRE(8, open(name, O_RDONLY) == -1 && errno == EACCES);
    char text[NAME_CAPACITY];
    REQUIRE(9, readlink(name, text, sizeof(text)) == -1 && errno == EACCES);
    int own = open("/proc/self/ns/uts", O_RDONLY);
    REQUIRE(10, own >= 0 && setns(own, CLONE_NEWUTS) == -1 && errno == EPERM);
    return 0;
}

static int uts_checks(void) {
    static int (*const bodies[])(void) = { names_body, unshare_body, setns_body, clone_body, visible_body, privilege_body };
    static const char *const names[] = { "names", "unshare", "setns", "clone", "another process", "privileges" };
    for (unsigned index = 0; index < sizeof(bodies) / sizeof(bodies[0]); index++) {
        int result = run_child(bodies[index]);
        if (result != 0) {
            snprintf(detail, sizeof(detail), "%s: step %d failed", names[index], result);
            return 0;
        }
    }
    return 1;
}

int main(void) {
    int passed = directory_checks();
    if (passed) passed = uts_checks();
    if (sethostname("ocarina", 7) != 0 || setdomainname("(none)", 6) != 0) passed = fail("the boot names could not be restored, errno %ld (%ld)", errno, 0);
    report("NAMESPACES", passed);
    return 0;
}
