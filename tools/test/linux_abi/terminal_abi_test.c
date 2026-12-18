/* Terminal ABI test (glibc -static, run by the step-6 autostart as root): pseudoterminals, line discipline, controlling terminals and job control. See docs/kernel/linux-abi.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define DETAIL_LENGTH      160
#define PATH_CAPACITY      64
#define TEXT_CAPACITY      1024
#define WAIT_MILLISECONDS  8000
#define QUIET_MILLISECONDS 150
#define WATCHDOG_SECONDS   120
#define SLAVE_MAJOR        136
#define SLAVE_MODE         0620
#define BUSYBOX            "/mnt/sda/bin/busybox"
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

static long now_milliseconds(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec * 1000L + time.tv_nsec / 1000000L;
}

typedef struct {
    int  master, slave;
    char path[PATH_CAPACITY];
} pty_t;

static int pty_create(pty_t *pty) {
    pty->master = posix_openpt(O_RDWR | O_NOCTTY);
    if (pty->master < 0 || grantpt(pty->master) < 0 || unlockpt(pty->master) < 0) return -1;
    if (ptsname_r(pty->master, pty->path, sizeof(pty->path)) != 0) return -1;
    pty->slave = open(pty->path, O_RDWR | O_NOCTTY);
    return pty->slave < 0 ? -1 : 0;
}

static void pty_close(const pty_t *pty) {
    close(pty->slave);
    close(pty->master);
}

/* One read after waiting for data: the byte count, 0 at end of file, -1 on timeout or error. */
static long read_some(int descriptor, char *buffer, size_t size, int milliseconds) {
    struct pollfd watch = { .fd = descriptor, .events = POLLIN };
    if (poll(&watch, 1, milliseconds) <= 0) return -1;
    return read(descriptor, buffer, size);
}

/* Reads until length bytes or the timeout; returns how many arrived. */
static long read_exact(int descriptor, char *buffer, size_t length, int milliseconds) {
    size_t total = 0;
    long end = now_milliseconds() + milliseconds;
    while (total < length && now_milliseconds() < end) {
        long count = read_some(descriptor, buffer + total, length - total, (int)(end - now_milliseconds()));
        if (count <= 0) break;
        total += (size_t)count;
    }
    return (long)total;
}

static void drain(int descriptor) {
    char buffer[TEXT_CAPACITY];
    while (read_some(descriptor, buffer, sizeof(buffer), QUIET_MILLISECONDS) > 0) { }
}

static int master_to_slave_is(const pty_t *pty, const char *typed, const char *expected) {
    char buffer[TEXT_CAPACITY];
    size_t length = strlen(expected);
    drain(pty->master);
    if (write(pty->master, typed, strlen(typed)) < 0) return 0;
    long count = read_exact(pty->slave, buffer, length, WAIT_MILLISECONDS);
    return count == (long)length && memcmp(buffer, expected, length) == 0;
}

static int slave_to_master_is(const pty_t *pty, const char *printed, const char *expected) {
    char buffer[TEXT_CAPACITY];
    size_t length = strlen(expected);
    drain(pty->master);
    if (write(pty->slave, printed, strlen(printed)) < 0) return 0;
    long count = read_exact(pty->master, buffer, length, WAIT_MILLISECONDS);
    return count == (long)length && memcmp(buffer, expected, length) == 0;
}

/* ── Opening a pseudoterminal ────────────────────────────────────────── */

static int open_checks(void) {
    int master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    unsigned number = 0;
    char path[PATH_CAPACITY];
    if (master < 0 || ioctl(master, TIOCGPTN, &number) < 0) return fail("/dev/ptmx: open %ld or TIOCGPTN failed (errno %ld)", master, errno);
    snprintf(path, sizeof(path), "/dev/pts/%u", number);
    if (open(path, O_RDWR | O_NOCTTY) >= 0 || errno != EIO) return fail("a locked slave opened, errno %ld (%ld)", errno, 0);
    int unlock = 0;
    if (ioctl(master, TIOCSPTLCK, &unlock) < 0) return fail("TIOCSPTLCK failed, errno %ld (%ld)", errno, 0);
    int slave = open(path, O_RDWR | O_NOCTTY);
    if (slave < 0) return fail("open of an unlocked slave failed, errno %ld (%ld)", errno, 0);
    struct stat status;
    if (fstat(slave, &status) < 0 || !S_ISCHR(status.st_mode) || major(status.st_rdev) != SLAVE_MAJOR || minor(status.st_rdev) != number ||
        (status.st_mode & 0777) != SLAVE_MODE)
        return fail("slave stat: mode %lo, rdev major %ld", (long)status.st_mode, major(status.st_rdev));
    if (!isatty(slave) || !isatty(master)) return fail("isatty is false (%ld, %ld)", isatty(slave), isatty(master));
    char link[PATH_CAPACITY] = { 0 }, name[PATH_CAPACITY];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", slave);
    if (readlink(name, link, sizeof(link) - 1) < 0 || strcmp(link, path) != 0) return fail("fd link of the slave is not its /dev/pts name (%ld, %ld)", 0, 0);
    pty_t other;
    if (pty_create(&other) < 0) return fail("posix_openpt, grantpt, unlockpt and ptsname_r failed, errno %ld (%ld)", errno, 0);
    if (strcmp(other.path, path) == 0) return fail("two masters got the same slave %ld (%ld)", number, 0);
    pty_close(&other);
    close(slave);
    close(master);
    return 1;
}

/* ── Line discipline ─────────────────────────────────────────────────── */

static int canonical_checks(const pty_t *pty) {
    char buffer[TEXT_CAPACITY];
    if (!master_to_slave_is(pty, "hello\n", "hello\n")) return fail("canonical line not delivered (%ld, %ld)", 0, 0);
    if (read_exact(pty->master, buffer, 7, WAIT_MILLISECONDS) != 7 || memcmp(buffer, "hello\r\n", 7) != 0) return fail("echo of a line is not hello CR LF (%ld, %ld)", 0, 0);
    if (!master_to_slave_is(pty, "abx\x7f" "c\n", "abc\n")) return fail("erase character not applied (%ld, %ld)", 0, 0);
    if (!master_to_slave_is(pty, "junk\x15ok\n", "ok\n")) return fail("kill character not applied (%ld, %ld)", 0, 0);
    if (!master_to_slave_is(pty, "one two\x17x\n", "one x\n")) return fail("word erase not applied (%ld, %ld)", 0, 0);
    if (!master_to_slave_is(pty, "x\r", "x\n")) return fail("ICRNL not applied (%ld, %ld)", 0, 0);
    if (!master_to_slave_is(pty, "\x16\x03\n", "\x03\n")) return fail("literal next not applied (%ld, %ld)", 0, 0);
    if (!master_to_slave_is(pty, "abcdef\n", "abc") || read_exact(pty->slave, buffer, 4, WAIT_MILLISECONDS) != 4 || memcmp(buffer, "def\n", 4) != 0)
        return fail("a line is not split over two small reads (%ld, %ld)", 0, 0);
    if (write(pty->master, "ab\x04", 3) != 3 || read(pty->slave, buffer, sizeof(buffer)) != 2 || memcmp(buffer, "ab", 2) != 0)
        return fail("end of file with pending text not delivered (%ld, %ld)", 0, 0);
    if (write(pty->master, "\x04", 1) != 1 || read(pty->slave, buffer, sizeof(buffer)) != 0) return fail("end of file on an empty line is not a zero read (%ld, %ld)", 0, 0);
    int available = -1;
    if (write(pty->master, "xyz", 3) != 3) return fail("write to master failed (%ld, %ld)", 0, 0);
    usleep(50000);
    if (ioctl(pty->slave, FIONREAD, &available) < 0 || available != 0) return fail("FIONREAD counts a line in progress: %ld (%ld)", available, 0);
    if (write(pty->master, "\n", 1) != 1) return fail("write to master failed (%ld, %ld)", 0, 0);
    usleep(50000);
    if (ioctl(pty->slave, FIONREAD, &available) < 0 || available != 4) return fail("FIONREAD of a finished line is %ld, expected 4 (%ld)", available, 0);
    return read(pty->slave, buffer, sizeof(buffer)) == 4 ? 1 : fail("line read failed (%ld, %ld)", 0, 0);
}

static int output_checks(const pty_t *pty) {
    if (!slave_to_master_is(pty, "a\nb", "a\r\nb")) return fail("output processing ONLCR missing (%ld, %ld)", 0, 0);
    struct termios attributes;
    tcgetattr(pty->slave, &attributes);
    attributes.c_oflag &= ~(tcflag_t)OPOST;
    tcsetattr(pty->slave, TCSANOW, &attributes);
    if (!slave_to_master_is(pty, "a\nb", "a\nb")) return fail("output is processed with OPOST off (%ld, %ld)", 0, 0);
    attributes.c_oflag |= OPOST;
    attributes.c_lflag &= ~(tcflag_t)ECHO;
    tcsetattr(pty->slave, TCSANOW, &attributes);
    drain(pty->master);
    char buffer[TEXT_CAPACITY];
    if (write(pty->master, "quiet\n", 6) != 6 || read_exact(pty->slave, buffer, 6, WAIT_MILLISECONDS) != 6) return fail("typing with ECHO off failed (%ld, %ld)", 0, 0);
    if (read_some(pty->master, buffer, sizeof(buffer), QUIET_MILLISECONDS) > 0) return fail("a character was echoed with ECHO off (%ld, %ld)", 0, 0);
    attributes.c_lflag |= ECHO;
    tcsetattr(pty->slave, TCSANOW, &attributes);
    return 1;
}

static int raw_checks(const pty_t *pty) {
    struct termios saved, raw;
    char buffer[TEXT_CAPACITY];
    tcgetattr(pty->slave, &saved);
    raw = saved;
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(pty->slave, TCSANOW, &raw) < 0) return fail("tcsetattr raw failed, errno %ld (%ld)", errno, 0);
    if (!master_to_slave_is(pty, "z", "z")) return fail("a raw byte is not delivered at once (%ld, %ld)", 0, 0);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(pty->slave, TCSANOW, &raw);
    if (read(pty->slave, buffer, sizeof(buffer)) != 0) return fail("VMIN 0 VTIME 0 read did not return 0 (%ld, %ld)", 0, 0);
    raw.c_cc[VTIME] = 3;
    tcsetattr(pty->slave, TCSANOW, &raw);
    long start = now_milliseconds();
    long count = read(pty->slave, buffer, sizeof(buffer));
    long elapsed = now_milliseconds() - start;
    if (count != 0 || elapsed < 250 || elapsed > 3000) return fail("VMIN 0 VTIME 3 read returned %ld after %ld ms", count, elapsed);
    raw.c_cc[VMIN] = 4;
    raw.c_cc[VTIME] = 3;
    tcsetattr(pty->slave, TCSANOW, &raw);
    if (write(pty->master, "ab", 2) != 2) return fail("write to master failed (%ld, %ld)", 0, 0);
    start = now_milliseconds();
    count = read(pty->slave, buffer, sizeof(buffer));
    elapsed = now_milliseconds() - start;
    if (count != 2 || elapsed < 250 || elapsed > 3000) return fail("VMIN 4 VTIME 3 read returned %ld after %ld ms", count, elapsed);
    raw.c_cc[VTIME] = 0;
    tcsetattr(pty->slave, TCSANOW, &raw);
    if (write(pty->master, "abcd", 4) != 4 || read(pty->slave, buffer, sizeof(buffer)) != 4) return fail("VMIN 4 read did not return 4 bytes (%ld, %ld)", 0, 0);
    if (write(pty->master, "stale", 5) != 5) return fail("write to master failed (%ld, %ld)", 0, 0);
    usleep(50000);
    if (tcsetattr(pty->slave, TCSAFLUSH, &saved) < 0) return fail("tcsetattr TCSAFLUSH failed, errno %ld (%ld)", errno, 0);
    int available = -1;
    ioctl(pty->slave, FIONREAD, &available);
    return available == 0 ? 1 : fail("TCSAFLUSH left %ld bytes of input (%ld)", available, 0);
}

static int window_checks(const pty_t *pty) {
    struct winsize set = { .ws_row = 30, .ws_col = 100, .ws_xpixel = 7, .ws_ypixel = 9 }, got = { 0 };
    if (ioctl(pty->master, TIOCSWINSZ, &set) < 0 || ioctl(pty->slave, TIOCGWINSZ, &got) < 0) return fail("window size ioctl failed, errno %ld (%ld)", errno, 0);
    return memcmp(&set, &got, sizeof(set)) == 0 ? 1 : fail("window size read back as %ld rows (%ld)", got.ws_row, 0);
}

static int line_discipline_checks(void) {
    pty_t pty;
    if (pty_create(&pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    int passed = canonical_checks(&pty) && output_checks(&pty) && raw_checks(&pty) && window_checks(&pty);
    pty_close(&pty);
    return passed;
}

/* ── Hang-up and readiness ───────────────────────────────────────────── */

static int poll_events(int descriptor, short events) {
    struct pollfd watch = { .fd = descriptor, .events = events };
    return poll(&watch, 1, 0) < 0 ? -1 : watch.revents;
}

static int master_close_checks(void) {
    pty_t pty;
    char buffer[TEXT_CAPACITY];
    if (pty_create(&pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    if (!(poll_events(pty.slave, POLLOUT) & POLLOUT) || (poll_events(pty.slave, POLLIN) & POLLIN)) return fail("a fresh slave is not just writable (%ld, %ld)", 0, 0);
    if (!(poll_events(pty.master, POLLOUT) & POLLOUT) || (poll_events(pty.master, POLLIN | POLLHUP) & (POLLIN | POLLHUP))) return fail("a fresh master is not just writable (%ld, %ld)", 0, 0);
    close(pty.master);
    if (read(pty.slave, buffer, sizeof(buffer)) != 0) return fail("a slave read after the master closed did not see end of file (%ld, %ld)", 0, 0);
    if (write(pty.slave, "x", 1) != -1 || errno != EIO) return fail("a slave write after the master closed gave errno %ld (%ld)", errno, 0);
    if (!(poll_events(pty.slave, POLLIN) & POLLHUP)) return fail("a slave of a closed master has no POLLHUP (%ld, %ld)", 0, 0);
    if (open(pty.path, O_RDWR | O_NOCTTY) >= 0 || errno != ENOENT) return fail("/dev/pts node survived the master, errno %ld (%ld)", errno, 0);
    close(pty.slave);
    return 1;
}

static int slave_close_checks(void) {
    pty_t pty;
    char buffer[TEXT_CAPACITY];
    if (pty_create(&pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    if (write(pty.slave, "tail", 4) != 4) return fail("slave write failed, errno %ld (%ld)", errno, 0);
    close(pty.slave);
    if (!(poll_events(pty.master, POLLIN) & POLLHUP)) return fail("a master of a closed slave has no POLLHUP (%ld, %ld)", 0, 0);
    if (read(pty.master, buffer, sizeof(buffer)) != 4) return fail("the output written before the close is lost (%ld, %ld)", 0, 0);
    if (read(pty.master, buffer, sizeof(buffer)) != -1 || errno != EIO) return fail("a master read after the slave closed gave errno %ld (%ld)", errno, 0);
    close(pty.master);
    return 1;
}

static int pseudoterminal_checks(void) {
    return open_checks() && line_discipline_checks() && master_close_checks() && slave_close_checks();
}

/* ── Sessions and the controlling terminal ───────────────────────────── */

/* Runs body in a child and returns its exit status (a step number) or -1 when it died. */
static int run_child(int (*body)(const pty_t *), const pty_t *pty) {
    pid_t child = fork();
    if (child == 0) {
        _exit(body(pty));
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

/* Fields 5 to 8 of /proc/self/stat after the name: pgrp, session, tty_nr and tpgid. */
static int read_terminal_fields(long *fields) {
    char text[TEXT_CAPACITY];
    int descriptor = open("/proc/self/stat", O_RDONLY);
    long count = descriptor < 0 ? -1 : read(descriptor, text, sizeof(text) - 1);
    if (descriptor >= 0) close(descriptor);
    if (count <= 0) return -1;
    text[count] = 0;
    char state;
    long parent;
    return sscanf(strrchr(text, ')') + 1, " %c %ld %ld %ld %ld %ld", &state, &parent, &fields[0], &fields[1], &fields[2], &fields[3]) == 6 ? 0 : -1;
}

static int tty_leader_body(const pty_t *pty) {
    setsid();
    int terminal = open(pty->path, O_RDWR);
    REQUIRE(1, terminal >= 0);
    pid_t group = -1, session = -1;
    REQUIRE(2, ioctl(terminal, TIOCGPGRP, &group) == 0 && group == getpgrp());
    REQUIRE(3, ioctl(terminal, TIOCGSID, &session) == 0 && session == getpid());
    int controlling = open("/dev/tty", O_RDWR);
    REQUIRE(4, controlling >= 0 && tcgetpgrp(controlling) == getpgrp());
    struct stat status;
    long fields[4];
    REQUIRE(5, fstat(terminal, &status) == 0 && read_terminal_fields(fields) == 0);
    REQUIRE(6, fields[0] == getpgrp() && fields[1] == getsid(0) && fields[2] == (long)status.st_rdev && fields[3] == getpgrp());
    REQUIRE(7, tcsetpgrp(terminal, 1) == -1 && errno == EPERM);
    REQUIRE(8, tcsetpgrp(terminal, getpgrp()) == 0);
    pid_t child = fork();
    if (child == 0) {
        int inherited = open("/dev/tty", O_RDWR);
        _exit(inherited >= 0 && tcgetpgrp(inherited) == getpgrp() ? 0 : 1);
    }
    int result;
    REQUIRE(9, waitpid(child, &result, 0) == child && WEXITSTATUS(result) == 0);
    child = fork();
    if (child == 0) {
        setsid();
        int stolen = open(pty->path, O_RDWR | O_NOCTTY);
        _exit(stolen >= 0 && ioctl(stolen, TIOCSCTTY, 0) == -1 && errno == EPERM && open("/dev/tty", O_RDWR) < 0 && errno == ENXIO ? 0 : 1);
    }
    REQUIRE(10, waitpid(child, &result, 0) == child && WEXITSTATUS(result) == 0);
    child = fork();
    if (child == 0) _exit(ioctl(terminal, TIOCSCTTY, 0) == -1 && errno == EPERM ? 0 : 1);
    REQUIRE(11, waitpid(child, &result, 0) == child && WEXITSTATUS(result) == 0);
    child = fork();
    if (child == 0) {
        setsid();
        _exit(open("/dev/tty", O_RDWR) < 0 && errno == ENXIO ? 0 : 1);
    }
    REQUIRE(12, waitpid(child, &result, 0) == child && WEXITSTATUS(result) == 0);
    return 0;
}

static int explicit_acquire_body(const pty_t *pty) {
    setsid();
    signal(SIGHUP, SIG_IGN);
    int terminal = open(pty->path, O_RDWR | O_NOCTTY);
    REQUIRE(1, terminal >= 0 && open("/dev/tty", O_RDWR) < 0 && errno == ENXIO);
    REQUIRE(2, ioctl(terminal, TIOCSCTTY, 0) == 0 && ioctl(terminal, TIOCSCTTY, 0) == 0);
    REQUIRE(3, tcgetpgrp(terminal) == getpgrp());
    int controlling = open("/dev/tty", O_RDWR);
    REQUIRE(4, controlling >= 0);
    REQUIRE(5, ioctl(terminal, TIOCNOTTY) == 0);
    REQUIRE(6, open("/dev/tty", O_RDWR) < 0 && errno == ENXIO && tcgetpgrp(terminal) == -1 && errno == ENOTTY);
    return 0;
}

static int session_checks(void) {
    pty_t pty;
    if (pty_create(&pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    int leader = run_child(tty_leader_body, &pty);
    if (leader != 0) return fail("controlling terminal of a session leader: step %ld failed (%ld)", leader, 0);
    pty_close(&pty);
    if (pty_create(&pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    int acquire = run_child(explicit_acquire_body, &pty);
    pty_close(&pty);
    return acquire == 0 ? 1 : fail("TIOCSCTTY and TIOCNOTTY: step %ld failed (%ld)", acquire, 0);
}

/* ── Terminal signals and job control ────────────────────────────────── */

static int sent_signal;

static void note_signal(int signal) { sent_signal = signal; }

/* A job in the process group group (0: a group of its own); both sides set it, so it holds before either runs on. */
static pid_t start_job(int pause_instead_of_exit, pid_t group) {
    pid_t job = fork();
    if (job == 0) {
        setpgid(0, group);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        if (pause_instead_of_exit) pause();
        _exit(0);
    }
    setpgid(job, group);
    return job;
}

/* The shell's part of a foreground change: its own group is in the background now, so SIGTTOU stays ignored like a real shell does. */
static int make_foreground(int terminal, pid_t group) { return tcsetpgrp(terminal, group); }

static void announce(int notify, char stage) { if (write(notify, &stage, 1) != 1) _exit(99); }

/* Waits for the stage letter the test process answers a printed marker with. */
static int await_reply(int reply) {
    char stage;
    return read(reply, &stage, 1) == 1;
}

static int keyboard_signals_body(const pty_t *pty, int notify, int reply) {
    setsid();
    int terminal = open(pty->path, O_RDWR);
    signal(SIGTTOU, SIG_IGN);
    int status;
    const char keys[] = { 'C', 'Z', '\\' };
    const int expected[] = { SIGINT, SIGTSTP, SIGQUIT };
    for (int key = 0; key < 3; key++) {
        pid_t job = start_job(1, 0);
        REQUIRE(1 + key * 5, make_foreground(terminal, job) == 0 && tcgetpgrp(terminal) == job);
        announce(notify, keys[key]);
        REQUIRE(2 + key * 5, await_reply(reply));
        REQUIRE(3 + key * 5, waitpid(job, &status, WUNTRACED) == job);
        if (expected[key] == SIGTSTP) {
            REQUIRE(4 + key * 5, WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP);
            kill(job, SIGKILL);
            waitpid(job, &status, 0);
        } else {
            REQUIRE(4 + key * 5, WIFSIGNALED(status) && WTERMSIG(status) == expected[key]);
        }
        REQUIRE(5 + key * 5, make_foreground(terminal, getpgrp()) == 0);
    }
    return 0;
}

static int hangup_body(const pty_t *pty, int notify, int reply) {
    setsid();
    int terminal = open(pty->path, O_RDWR);
    signal(SIGTTOU, SIG_IGN);
    pid_t running = start_job(1, 0);
    pid_t stopped = start_job(1, running);
    signal(SIGHUP, note_signal);
    REQUIRE(1, make_foreground(terminal, running) == 0);
    kill(stopped, SIGSTOP);
    int status;
    REQUIRE(2, waitpid(stopped, &status, WUNTRACED) == stopped && WIFSTOPPED(status));
    announce(notify, 'H');
    REQUIRE(3, await_reply(reply));
    REQUIRE(4, waitpid(running, &status, 0) == running && WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP);
    REQUIRE(5, waitpid(stopped, &status, 0) == stopped && WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP);
    for (int attempt = 0; attempt < 100 && sent_signal != SIGHUP; attempt++) usleep(10000);
    REQUIRE(6, sent_signal == SIGHUP);
    REQUIRE(7, open("/dev/tty", O_RDWR) < 0 && errno == ENXIO);
    return 0;
}

/* SIGWINCH is blocked before the fork, so it cannot arrive between the check and the wait. */
static void winch_job(const sigset_t *waiting) {
    while (sent_signal != SIGWINCH) sigsuspend(waiting);
    _exit(0);
}

static int window_signal_body(const pty_t *pty, int notify, int reply) {
    setsid();
    int terminal = open(pty->path, O_RDWR);
    signal(SIGTTOU, SIG_IGN);
    signal(SIGWINCH, note_signal);
    sigset_t blocked, waiting;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGWINCH);
    sigprocmask(SIG_BLOCK, &blocked, &waiting);
    pid_t job = fork();
    if (job == 0) {
        setpgid(0, 0);
        winch_job(&waiting);
    }
    setpgid(job, job);
    REQUIRE(1, make_foreground(terminal, job) == 0);
    usleep(300000);
    announce(notify, 'W');
    REQUIRE(2, await_reply(reply));
    int status;
    REQUIRE(3, waitpid(job, &status, 0) == job && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return 0;
}

static int background_body(const pty_t *pty, int notify, int reply) {
    setsid();
    int terminal = open(pty->path, O_RDWR);
    signal(SIGTTOU, SIG_IGN);
    pid_t reader = fork();
    if (reader == 0) {
        setpgid(0, 0);
        char text[16];
        _exit(read(terminal, text, sizeof(text)) == 3 && memcmp(text, "go\n", 3) == 0 ? 0 : 1);
    }
    setpgid(reader, reader);
    int status;
    REQUIRE(1, waitpid(reader, &status, WUNTRACED) == reader && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTIN);
    REQUIRE(2, make_foreground(terminal, reader) == 0);
    kill(-reader, SIGCONT);
    announce(notify, 'G');
    REQUIRE(3, await_reply(reply));
    REQUIRE(4, waitpid(reader, &status, 0) == reader && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    pid_t ignorer = fork();
    if (ignorer == 0) {
        setpgid(0, 0);
        signal(SIGTTIN, SIG_IGN);
        char text[16];
        _exit(read(terminal, text, sizeof(text)) == -1 && errno == EIO ? 0 : 1);
    }
    setpgid(ignorer, ignorer);
    REQUIRE(5, waitpid(ignorer, &status, 0) == ignorer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct termios attributes;
    tcgetattr(terminal, &attributes);
    attributes.c_lflag |= TOSTOP;
    REQUIRE(6, tcsetattr(terminal, TCSANOW, &attributes) == 0);
    pid_t writer = fork();
    if (writer == 0) {
        setpgid(0, 0);
        signal(SIGTTOU, SIG_DFL);
        _exit(write(terminal, "x", 1) == 1 ? 0 : 1);
    }
    setpgid(writer, writer);
    REQUIRE(7, waitpid(writer, &status, WUNTRACED) == writer && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTOU);
    kill(writer, SIGKILL);
    waitpid(writer, &status, 0);
    return 0;
}

typedef int (*scenario_t)(const pty_t *, int, int);

/* Runs a session leader scenario; script writes the keys the scenario asks for after each stage letter it announces. */
static int run_scenario(scenario_t scenario, void (*script)(const pty_t *, char)) {
    pty_t pty;
    int notify[2], reply[2];
    if (pty_create(&pty) < 0 || pipe(notify) < 0 || pipe(reply) < 0) return -2;
    pid_t leader = fork();
    if (leader == 0) {
        close(notify[0]);
        close(reply[1]);
        close(pty.master);
        _exit(scenario(&pty, notify[1], reply[0]));
    }
    close(notify[1]);
    close(reply[0]);
    char stage;
    while (read_some(notify[0], &stage, 1, WAIT_MILLISECONDS) == 1) {
        script(&pty, stage);
        if (write(reply[1], &stage, 1) != 1) break;
    }
    int status;
    int result = waitpid(leader, &status, 0) == leader && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    pty_close(&pty);
    return result;
}

static void type_key(const pty_t *pty, char stage) {
    const char control = stage == 'C' ? 0x03 : stage == 'Z' ? 0x1A : 0x1C;
    usleep(300000);
    if (write(pty->master, &control, 1) != 1) _exit(98);
}

static void type_line(const pty_t *pty, char stage) {
    (void)stage;
    usleep(300000);
    if (write(pty->master, "go\n", 3) != 3) _exit(98);
}

static void resize(const pty_t *pty, char stage) {
    struct winsize size = { .ws_row = 40, .ws_col = 120 };
    (void)stage;
    ioctl(pty->master, TIOCSWINSZ, &size);
}

static void hang_up(const pty_t *pty, char stage) {
    (void)stage;
    close(pty->master);
}

static int signal_checks(void) {
    int result = run_scenario(keyboard_signals_body, type_key);
    if (result != 0) return fail("keyboard signals ^C ^Z ^\\ to the foreground group: step %ld failed (%ld)", result, 0);
    result = run_scenario(window_signal_body, resize);
    if (result != 0) return fail("SIGWINCH after TIOCSWINSZ: step %ld failed (%ld)", result, 0);
    result = run_scenario(background_body, type_line);
    if (result != 0) return fail("background SIGTTIN, EIO, SIGTTOU: step %ld failed (%ld)", result, 0);
    result = run_scenario(hangup_body, hang_up);
    return result == 0 ? 1 : fail("SIGHUP and SIGCONT when the master closes: step %ld failed (%ld)", result, 0);
}

/* The session leader exits: the foreground group gets SIGHUP and SIGCONT, though the terminal stays open. */
static int leader_exit_checks(void) {
    pty_t pty;
    if (pty_create(&pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    int ready[2];
    if (pipe(ready) < 0) return fail("pipe failed, errno %ld (%ld)", errno, 0);
    pid_t leader = fork();
    if (leader == 0) {
        setsid();
        int terminal = open(pty.path, O_RDWR);
        signal(SIGTTOU, SIG_IGN);
        pid_t job = start_job(1, 0);
        make_foreground(terminal, job);
        announce(ready[1], 'R');
        usleep(300000);
        _exit(0);
    }
    char stage;
    int status;
    long ready_count = read_some(ready[0], &stage, 1, WAIT_MILLISECONDS);
    int hung_up = 0;
    for (int collected = 0; collected < 2 && waitpid(-1, &status, 0) > 0; collected++)
        hung_up |= WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP;
    pty_close(&pty);
    return ready_count == 1 && hung_up ? 1 : fail("leader exit: ready %ld, foreground job did not die of SIGHUP (%ld)", ready_count, 0);
}

/* ── An interactive shell on a pseudoterminal ────────────────────────── */

typedef struct {
    pty_t pty;
    char  output[TEXT_CAPACITY * 8];
    size_t length, consumed;
} shell_t;

static int shell_wait_for(shell_t *shell, const char *needle) {
    long end = now_milliseconds() + WAIT_MILLISECONDS;
    for (;;) {
        shell->output[shell->length] = 0;
        char *found = strstr(shell->output + shell->consumed, needle);
        if (found) {
            shell->consumed = (size_t)(found - shell->output) + strlen(needle);
            return 1;
        }
        long remaining = end - now_milliseconds();
        if (remaining <= 0 || shell->length + 1 >= sizeof(shell->output)) return 0;
        long count = read_some(shell->pty.master, shell->output + shell->length, sizeof(shell->output) - shell->length - 1, (int)remaining);
        if (count <= 0) return 0;
        shell->length += (size_t)count;
    }
}

static int shell_send(shell_t *shell, const char *text) { return write(shell->pty.master, text, strlen(text)) == (ssize_t)strlen(text); }

static int shell_exchange(shell_t *shell, const char *text, const char *expected) {
    return shell_send(shell, text) && shell_wait_for(shell, expected);
}

static int shell_steps(shell_t *shell) {
    if (!shell_exchange(shell, "echo ready-$((6*7))\n", "ready-42")) return fail("shell: no answer to an echo command (%ld, %ld)", 0, 0);
    if (!shell_send(shell, BUSYBOX " sleep 60\n")) return fail("shell: write failed (%ld, %ld)", 0, 0);
    usleep(500000);
    if (!shell_exchange(shell, "\x03", "^C") || !shell_exchange(shell, "echo status=$?\n", "status=130")) return fail("shell: ^C did not end the foreground job with status 130 (%ld, %ld)", 0, 0);
    if (!shell_send(shell, BUSYBOX " sleep 60\n")) return fail("shell: write failed (%ld, %ld)", 0, 0);
    usleep(500000);
    if (!shell_exchange(shell, "\x1a", "Stopped")) return fail("shell: ^Z did not stop the foreground job (%ld, %ld)", 0, 0);
    if (!shell_exchange(shell, "jobs\n", "Stopped")) return fail("shell: jobs does not list the stopped job (%ld, %ld)", 0, 0);
    if (!shell_exchange(shell, "bg\n", "sleep 60") || !shell_exchange(shell, "jobs\n", "Running")) return fail("shell: bg did not continue the job (%ld, %ld)", 0, 0);
    if (!shell_exchange(shell, "fg\n", "sleep 60")) return fail("shell: fg did not bring the job back (%ld, %ld)", 0, 0);
    usleep(500000);
    if (!shell_exchange(shell, "\x03", "^C") || !shell_exchange(shell, "echo again=$?\n", "again=130")) return fail("shell: ^C after fg did not end the job (%ld, %ld)", 0, 0);
    if (!shell_send(shell, BUSYBOX " sleep 60 &\n") || !shell_exchange(shell, "jobs\n", "Running") || !shell_send(shell, "kill %1\n") ||
        !shell_send(shell, "wait %1\n") || !shell_exchange(shell, "echo end=$?\n", "end=143"))
        return fail("shell: a background job was not ended by kill (%ld, %ld)", 0, 0);
    return shell_send(shell, "exit 7\n") ? 1 : fail("shell: write failed (%ld, %ld)", 0, 0);
}

static int shell_checks(void) {
    shell_t *shell = calloc(1, sizeof(shell_t));
    if (!shell || pty_create(&shell->pty) < 0) return fail("pty_create failed, errno %ld (%ld)", errno, 0);
    pid_t child = fork();
    if (child == 0) {
        setsid();
        int terminal = open(shell->pty.path, O_RDWR);
        if (terminal < 0 || dup2(terminal, 0) < 0 || dup2(terminal, 1) < 0 || dup2(terminal, 2) < 0) _exit(126);
        close(shell->pty.master);
        execl(BUSYBOX, "busybox", "sh", (char *)NULL);
        _exit(127);
    }
    int passed = shell_steps(shell);
    int status;
    if (passed && (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 7)) passed = fail("shell: exit status %ld, expected 7 (%ld)", WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    if (!passed) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    pty_close(&shell->pty);
    free(shell);
    return passed;
}

/* No alarm in the kernel yet: a sleeping process kills the test when a scenario hangs. */
static pid_t start_watchdog(void) {
    pid_t test = getpid();
    pid_t watchdog = fork();
    if (watchdog == 0) {
        sleep(WATCHDOG_SECONDS);
        kill(test, SIGKILL);
        _exit(0);
    }
    return watchdog;
}

int main(void) {
    pid_t watchdog = start_watchdog();
    report("PTY", pseudoterminal_checks());
    report("TTY-SESSION", session_checks());
    report("TTY-SIGNALS", signal_checks() && leader_exit_checks());
    report("TTY-SHELL", shell_checks());
    kill(watchdog, SIGKILL);
    return 0;
}
