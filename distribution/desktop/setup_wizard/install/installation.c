/* distribution/desktop/setup_wizard/install/installation.c — ocarina-install as a child: its progress stream and log share one pipe, read without blocking (docs/desktop/setup-wizard.md#install). */
#include "installation.h"
#include "disk/disk.h"
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define INSTALLER_PATH        "/sbin/ocarina-install"
#define PROGRESS_DESCRIPTOR   3
#define PROGRESS_ARGUMENT     "3"
#define STANDARD_ERROR        2
#define PLAN_DIRECTORY        "/run/ocarina"
#define PLAN_DIRECTORY_MODE   0755
#define READ_CHUNK            4096
#define STEP_NAME_CAPACITY    16
#define ESTIMATE_PERCENT      5             /* below this the pace says little */
#define COMPLETE_PERCENT      100
#define PROGRESS_PREFIX       "progress "
#define FAILED_PREFIX         "failed "
#define INSTALLED_LINE        "installed"

extern char **environ;

static const char *const step_names[INSTALLATION_STEP_COUNT] = { "disk", "system", "account", "finish" };

static void failure_set(installation_t *installation, const char *reason) {
    snprintf(installation->failure, sizeof(installation->failure), "%s", reason);
    installation->state = INSTALLATION_FAILED;
}

/* The pipe's write end becomes the installer's standard error and descriptor 3, so its log and its stream both reach us. */
static int installer_spawn(installation_t *installation, const char *plan_path, int write_end) {
    char *arguments[] = { INSTALLER_PATH, "--plan", (char *)plan_path, "--configured", "--progress", PROGRESS_ARGUMENT, NULL };
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return -1;
    int result = posix_spawn_file_actions_adddup2(&actions, write_end, STANDARD_ERROR) == 0 &&
                 posix_spawn_file_actions_adddup2(&actions, write_end, PROGRESS_DESCRIPTOR) == 0 &&
                 posix_spawn(&installation->process, INSTALLER_PATH, &actions, NULL, arguments, environ) == 0 ? 0 : -1;
    posix_spawn_file_actions_destroy(&actions);
    return result;
}

int installation_start(installation_t *installation, const setup_answers_t *answers) {
    *installation = (installation_t){ .state = INSTALLATION_RUNNING, .descriptor = -1, .process = -1 };
    clock_gettime(CLOCK_MONOTONIC, &installation->started);
    if ((mkdir(PLAN_DIRECTORY, PLAN_DIRECTORY_MODE) < 0 && errno != EEXIST) || setup_plan_write(answers, SETUP_DISK_PLAN_PATH) < 0) {
        failure_set(installation, "cannot write the partition plan " SETUP_DISK_PLAN_PATH);
        return -1;
    }
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) < 0) { failure_set(installation, "cannot create a pipe for the installer"); return -1; }
    int spawned = installer_spawn(installation, SETUP_DISK_PLAN_PATH, ends[1]);
    close(ends[1]);
    if (spawned < 0 || fcntl(ends[0], F_SETFL, O_NONBLOCK) < 0) {
        close(ends[0]);
        failure_set(installation, "cannot start " INSTALLER_PATH);
        return -1;
    }
    installation->descriptor = ends[0];
    printf("[setup] installing on /dev/%s\n", answers->disk);
    fflush(stdout);
    return 0;
}

static void log_add(installation_t *installation, const char *line) {
    snprintf(installation->log[installation->log_next], INSTALLATION_LINE_CAPACITY, "%s", line);
    installation->log_next = (installation->log_next + 1) % INSTALLATION_LOG_LINES;
    if (installation->log_count < INSTALLATION_LOG_LINES) installation->log_count++;
    fprintf(stderr, "%s\n", line);
}

/* "progress <percent> <step>". */
static void progress_handle(installation_t *installation, const char *text) {
    int percent;
    char name[STEP_NAME_CAPACITY];
    if (sscanf(text, "%d %15s", &percent, name) != 2 || percent < 0 || percent > COMPLETE_PERCENT) return;
    for (int step = 0; step < INSTALLATION_STEP_COUNT; step++) {
        if (strcmp(step_names[step], name) != 0) continue;
        if (installation->step != (installation_step_t)step) printf("[setup] install step: %s\n", name);
        installation->percent = percent;
        installation->step = (installation_step_t)step;
        return;
    }
}

static void line_handle(installation_t *installation, const char *line) {
    if (strncmp(line, PROGRESS_PREFIX, strlen(PROGRESS_PREFIX)) == 0) progress_handle(installation, line + strlen(PROGRESS_PREFIX));
    else if (strcmp(line, INSTALLED_LINE) == 0) installation->installed = 1;
    else if (strncmp(line, FAILED_PREFIX, strlen(FAILED_PREFIX)) == 0) snprintf(installation->failure, sizeof(installation->failure), "%s", line + strlen(FAILED_PREFIX));
    else log_add(installation, line);
}

/* Lines longer than the buffer are cut; the rest of such a line is dropped. */
static void bytes_handle(installation_t *installation, const char *bytes, size_t count) {
    for (size_t index = 0; index < count; index++) {
        if (bytes[index] != '\n') {
            if (installation->pending_length + 1 < INSTALLATION_LINE_CAPACITY) installation->pending[installation->pending_length++] = bytes[index];
            continue;
        }
        installation->pending[installation->pending_length] = '\0';
        installation->pending_length = 0;
        line_handle(installation, installation->pending);
    }
}

/* End of the stream: the installer exited; its status and last line decide. */
static void stream_end(installation_t *installation) {
    close(installation->descriptor);
    installation->descriptor = -1;
    int status = 0;
    while (waitpid(installation->process, &status, 0) < 0 && errno == EINTR) {}
    char reason[INSTALLATION_LINE_CAPACITY];
    if (installation->installed && WIFEXITED(status) && WEXITSTATUS(status) == 0) installation->state = INSTALLATION_DONE;
    else if (installation->failure[0]) installation->state = INSTALLATION_FAILED;
    else {
        if (WIFSIGNALED(status)) snprintf(reason, sizeof(reason), "the installer was stopped by signal %d", WTERMSIG(status));
        else snprintf(reason, sizeof(reason), "the installer stopped with status %d", WEXITSTATUS(status));
        failure_set(installation, reason);
    }
    if (installation->state == INSTALLATION_DONE) printf("[setup] installed\n");
    else printf("[setup] install failed: %s\n", installation->failure);
    fflush(stdout);
}

void installation_read(installation_t *installation) {
    if (installation->descriptor < 0) return;
    char bytes[READ_CHUNK];
    for (;;) {
        ssize_t count = read(installation->descriptor, bytes, sizeof(bytes));
        if (count > 0) { bytes_handle(installation, bytes, (size_t)count); continue; }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && errno == EAGAIN) break;
        stream_end(installation);
        break;
    }
    fflush(stdout);
}

long installation_seconds_left(const installation_t *installation) {
    if (installation->percent < ESTIMATE_PERCENT) return -1;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed = (long)(now.tv_sec - installation->started.tv_sec);
    return elapsed * (COMPLETE_PERCENT - installation->percent) / installation->percent;
}

const char *installation_log_line(const installation_t *installation, int index) {
    int oldest = (installation->log_next - installation->log_count + INSTALLATION_LOG_LINES) % INSTALLATION_LOG_LINES;
    return installation->log[(oldest + index) % INSTALLATION_LOG_LINES];
}
