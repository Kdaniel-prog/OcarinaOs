/* distribution/installer/progress.c — "progress <percent> <step>" lines on the --progress descriptor, written only when a value changes (docs/desktop/installer.md#progress-stream). */
#include "progress.h"
#include "runtime.h"

#define NO_STREAM          (-1)
#define DISK_PERCENT       4     /* the disk steps are quick next to the copy */
#define COPY_END_PERCENT   98    /* sync takes the rest */
#define COMPLETE_PERCENT   100

static const char *const step_names[] = {
    [PROGRESS_STEP_DISK] = "disk", [PROGRESS_STEP_SYSTEM] = "system", [PROGRESS_STEP_ACCOUNT] = "account", [PROGRESS_STEP_FINISH] = "finish",
};

static struct {
    int             descriptor;
    uint32_t        disk_steps_done;
    uint64_t        copy_total;
    progress_step_t step;
    uint32_t        percent;
    int             sent;              /* a line went out, so step and percent hold what the reader knows */
} stream = { .descriptor = NO_STREAM };

void progress_open(int descriptor) {
    stream.descriptor = descriptor;
}

static void line_send(log_line_t *line) {
    if (stream.descriptor != NO_STREAM) log_line_write(line, stream.descriptor);
}

static void report(progress_step_t step, uint32_t percent) {
    if (stream.sent && stream.step == step && stream.percent == percent) return;
    stream.step = step;
    stream.percent = percent;
    stream.sent = 1;
    log_line_t line;
    log_line_begin(&line, "progress ");
    log_line_add_decimal(&line, percent);
    log_line_add(&line, " ");
    log_line_add(&line, step_names[step]);
    line_send(&line);
}

void progress_disk_step_done(void) {
    if (stream.disk_steps_done < PROGRESS_DISK_STEPS) stream.disk_steps_done++;
    report(PROGRESS_STEP_DISK, DISK_PERCENT * stream.disk_steps_done / PROGRESS_DISK_STEPS);
}

void progress_copy_total(uint64_t bytes) {
    stream.copy_total = bytes;
}

void progress_copied(progress_step_t step, uint64_t bytes) {
    uint64_t total = stream.copy_total > 0 ? stream.copy_total : 1;
    uint64_t share = bytes >= total ? COPY_END_PERCENT - DISK_PERCENT : (COPY_END_PERCENT - DISK_PERCENT) * bytes / total;
    report(step, DISK_PERCENT + (uint32_t)share);
}

void progress_finish_started(void) {
    report(PROGRESS_STEP_FINISH, COPY_END_PERCENT);
}

void progress_installed(void) {
    report(PROGRESS_STEP_FINISH, COMPLETE_PERCENT);
    log_line_t line;
    log_line_begin(&line, "installed");
    line_send(&line);
}

void progress_failed(const char *reason) {
    log_line_t line;
    log_line_begin(&line, "failed ");
    log_line_add(&line, reason);
    line_send(&line);
}
