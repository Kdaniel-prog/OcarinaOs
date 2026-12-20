/* distribution/desktop/task_manager/run_task/run_task.c — "Create new task": start a program by its command (docs/desktop/task-manager.md#run-new-task). */
#include "task_manager/task_manager.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define DIALOG_WIDTH    480.0f
#define DIALOG_PADDING  24.0f
#define DIALOG_RADIUS   8.0f
#define DIALOG_FILL     0xFF2B2B2Bu
#define DIALOG_SHADE    0x66000000u
#define FOOTER_FILL     0xFF202020u
#define TITLE_SIZE      20.0f
#define FIELD_HEIGHT    36.0f
#define BUTTON_WIDTH    120.0f
#define BUTTON_HEIGHT   36.0f
#define BUTTON_GAP      8.0f
#define LINE_GAP        10.0f
#define ARGUMENT_LIMIT  16
#define ERROR_COLOR     0xFFFF99A4u

void run_task_open(task_manager_t *task_manager) {
    task_manager->run_task = (run_task_t){ .open = 1, .fresh = 1 };
    task_manager->menu.open = 0;
}

/* Splits the command at spaces and starts it in its own session; a program that does not exist is reported, not started. */
static void run_task_start(task_manager_t *task_manager) {
    run_task_t *run_task = &task_manager->run_task;
    char command[COMMAND_CAPACITY], *arguments[ARGUMENT_LIMIT + 1];
    snprintf(command, sizeof(command), "%s", run_task->command);
    int count = 0;
    for (char *cursor = command, *word; count < ARGUMENT_LIMIT && (word = strsep(&cursor, " ")); )
        if (word[0]) arguments[count++] = word;
    arguments[count] = NULL;
    if (count == 0) return;
    int report[2];
    if (pipe2(report, O_CLOEXEC) < 0) { snprintf(run_task->error, sizeof(run_task->error), "Could not start it: %s", strerror(errno)); return; }
    pid_t child = fork();
    if (child == 0) {
        signal(SIGCHLD, SIG_DFL);
        setsid();
        execvp(arguments[0], arguments);
        int failure = errno;
        if (write(report[1], &failure, sizeof(failure)) < 0) _exit(126);
        _exit(127);
    }
    close(report[1]);
    int failure = child < 0 ? errno : 0;
    if (child > 0 && read(report[0], &failure, sizeof(failure)) != (ssize_t)sizeof(failure)) failure = 0;   /* the pipe closed on exec: it started */
    close(report[0]);
    if (failure) { snprintf(run_task->error, sizeof(run_task->error), "Could not start %s: %s", arguments[0], strerror(failure)); return; }
    snprintf(task_manager->status, sizeof(task_manager->status), "Started %s", arguments[0]);
    run_task->open = 0;
}

void run_task_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager) {
    run_task_t *run_task = &task_manager->run_task;
    if (!run_task->open) return;
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas), line = toolkit_text_line_height(canvas, TEXT_SIZE);
    float card_width = DIALOG_WIDTH < width - 2 * DIALOG_PADDING ? DIALOG_WIDTH : width - 2 * DIALOG_PADDING;
    float footer = BUTTON_HEIGHT + 2 * DIALOG_PADDING;
    float card_height = DIALOG_PADDING + toolkit_text_line_height(canvas, TITLE_SIZE) + LINE_GAP + 2 * line + LINE_GAP + FIELD_HEIGHT + LINE_GAP + line + DIALOG_PADDING + footer;
    toolkit_rectangle_t card = { (width - card_width) / 2, (height - card_height) / 2, card_width, card_height };
    toolkit_modal_begin(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, 0, width, height }, 0, DIALOG_SHADE, NULL, 0, 0 });
    toolkit_region(canvas, &(toolkit_region_t){ card, 0, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ card, DIALOG_RADIUS, DIALOG_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &(toolkit_rectangle_t){ card.x, card.y + card.height - footer, card.width, footer });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { card.x + 1, card.y + card.height - footer - DIALOG_RADIUS, card.width - 2, footer + DIALOG_RADIUS - 1 }, DIALOG_RADIUS,
                                               FOOTER_FILL, NULL, 0, 0 });
    toolkit_clip_restore(canvas, &saved);
    float x = card.x + DIALOG_PADDING, inner = card.width - 2 * DIALOG_PADDING, y = card.y + DIALOG_PADDING;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ "Create new task", x, y, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }) + LINE_GAP;
    y += toolkit_draw_text(canvas, &(toolkit_text_t){ "Type the name of a program, and OcarinaOs will start it for you.", x, y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                      TOOLKIT_COLOR_TEXT_SECONDARY, inner }) + LINE_GAP;
    if (run_task->fresh) { toolkit_focus_next(canvas); run_task->fresh = 0; }
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Open" });
    if (toolkit_text_field(canvas, &(toolkit_text_field_t){ { x, y, inner, FIELD_HEIGHT }, run_task->command, sizeof(run_task->command), "Open", NULL, 0 }))
        run_task->error[0] = 0;
    y += FIELD_HEIGHT + LINE_GAP;
    if (run_task->error[0])
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ run_task->error, x, y, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, ERROR_COLOR, inner });
    float button_y = card.y + card.height - DIALOG_PADDING - BUTTON_HEIGHT, button_x = card.x + card.width - DIALOG_PADDING - BUTTON_WIDTH;
    if (toolkit_button(canvas, &(toolkit_button_t){ { button_x, button_y, BUTTON_WIDTH, BUTTON_HEIGHT }, "Cancel", NULL, TOOLKIT_BUTTON_STANDARD, 0, 0, 0, 0 }))
        run_task->open = 0;
    if (toolkit_button(canvas, &(toolkit_button_t){ { button_x - BUTTON_WIDTH - BUTTON_GAP, button_y, BUTTON_WIDTH, BUTTON_HEIGHT }, "OK", NULL, TOOLKIT_BUTTON_ACCENT, 0, 0,
                                                    !run_task->command[0], 0 }))
        run_task_start(task_manager);
}

int run_task_key(task_manager_t *task_manager, const toolkit_key_t *key) {
    run_task_t *run_task = &task_manager->run_task;
    if (!run_task->open) return 0;
    if (key->keysym == XKB_KEY_Escape) { run_task->open = 0; return 1; }
    if ((key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) && run_task->command[0]) { run_task_start(task_manager); return 1; }
    return 0;
}
