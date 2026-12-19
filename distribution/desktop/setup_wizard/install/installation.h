/* distribution/desktop/setup_wizard/install/installation.h — runs ocarina-install and follows its progress stream (docs/desktop/setup-wizard.md#install). */
#pragma once
#include "answers.h"
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

/* The steps of ocarina-install's progress stream, in order (docs/desktop/installer.md#progress-stream). */
typedef enum {
    INSTALLATION_STEP_DISK,
    INSTALLATION_STEP_SYSTEM,
    INSTALLATION_STEP_ACCOUNT,
    INSTALLATION_STEP_FINISH,
    INSTALLATION_STEP_COUNT,
} installation_step_t;

typedef enum {
    INSTALLATION_RUNNING,
    INSTALLATION_DONE,
    INSTALLATION_FAILED,
} installation_state_t;

#define INSTALLATION_LINE_CAPACITY 256
#define INSTALLATION_LOG_LINES     8

typedef struct {
    installation_state_t state;
    installation_step_t  step;
    int                  percent;
    pid_t                process;
    int                  descriptor;           /* the read end of the installer's pipe; -1 once it ended */
    char                 pending[INSTALLATION_LINE_CAPACITY];   /* the start of a line whose end has not arrived */
    size_t               pending_length;
    int                  installed;            /* the stream ended with "installed" */
    char                 failure[INSTALLATION_LINE_CAPACITY];   /* the installer's "failed <reason>", or why it stopped */
    char                 log[INSTALLATION_LOG_LINES][INSTALLATION_LINE_CAPACITY];   /* its last log lines, a ring */
    int                  log_count, log_next;
    struct timespec      started;
} installation_t;

/* Writes the Disk page's plan and runs /sbin/ocarina-install on it, its stream on a pipe; 0, or -1 with the reason in failure. */
int  installation_start(installation_t *installation, const setup_answers_t *answers);
/* Reads everything the installer wrote so far without blocking. */
void installation_read(installation_t *installation);
/* Seconds left at the pace so far; -1 while too little is done to tell. */
long installation_seconds_left(const installation_t *installation);
/* The log lines, oldest first: index 0 to log_count - 1. */
const char *installation_log_line(const installation_t *installation, int index);
