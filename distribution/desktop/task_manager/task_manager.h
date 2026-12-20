/* distribution/desktop/task_manager/task_manager.h — ocarina-task-manager, the Task Manager of docs/design/task-manager-*-mockup.png (docs/desktop/task-manager.md). */
#pragma once
#include "toolkit.h"
#include "applications/applications.h"
#include "size_text/size_text.h"
#include "task_manager/sampling/sampling.h"

#define PAGE_TITLE_SIZE    20.0f           /* .page-header h1 */
#define PAGE_HEADER_HEIGHT 64.0f
#define PAGE_PADDING_LEFT  24.0f
#define PAGE_PADDING_RIGHT 20.0f
#define TEXT_SIZE          14.0f
#define DETAIL_SIZE        12.8f
#define CONTROL_RADIUS     4.0f
#define SEARCH_CAPACITY    64
#define STATUS_CAPACITY    160
#define COMMAND_CAPACITY   256

typedef enum {
    PAGE_PROCESSES,
    PAGE_PERFORMANCE,
    PAGE_COUNT,
} task_manager_page_t;

typedef enum {
    SORT_NAME,
    SORT_RUNS_AS,
    SORT_CPU,
    SORT_MEMORY,
    SORT_COUNT,
} process_sort_t;

typedef enum {
    RUNS_AS_LINUX,                         /* an ordinary Linux program */
    RUNS_AS_WINDOWS,                       /* a Windows program (.exe) */
    RUNS_AS_NATIVE,                        /* OcarinaOs itself: our programs and the kernel's threads */
} runs_as_t;

typedef enum {
    DEVICE_CPU,
    DEVICE_MEMORY,
    DEVICE_COUNT,
} device_t;

typedef struct {
    const process_sample_t *sample;
    const application_t    *application;   /* NULL: a background process */
    runs_as_t               runs_as;
} process_row_t;

typedef struct {
    int  open;
    int  fresh;                            /* opened since the last frame: the field takes the focus */
    char command[COMMAND_CAPACITY];
    char error[STATUS_CAPACITY];
} run_task_t;

typedef struct {
    toolkit_window_t    *window;
    application_list_t   applications;
    sampling_t           sampling;
    task_manager_page_t  page;
    int                  navigation_collapsed;   /* the menu button narrows the navigation to its icons */
    char                 search[SEARCH_CAPACITY];
    process_sort_t       sort;
    int                  descending;
    process_row_t       *rows;              /* the shown processes: programs with a desktop entry first, then the rest, each sorted */
    int                  row_count, row_capacity, app_count;
    int                  selected_pid;      /* 0: none; a pid keeps the selection through new samples and sorting */
    int                  selected_row;      /* the selected pid's row, or -1 */
    int                  focus_list;        /* the list takes the keyboard focus in the next frame */
    float                scroll, list_height;
    device_t             device;            /* the Performance page's chosen device */
    toolkit_menu_state_t menu;
    run_task_t           run_task;
    char                 status[STATUS_CAPACITY];   /* the last command's result */
} task_manager_t;

/* main.c: a command of the page header (.command). */
typedef struct {
    float       right, y;                  /* the command grows to the left of right */
    const char *icon, *label;
    int         primary, disabled;
} command_t;
/* Draws the command and returns 1 when it was activated; moves right to its left edge for the next command. */
int command_draw(toolkit_canvas_t *canvas, command_t *command);

/* processes/processes.c */
/* Builds the shown rows again: after a new sample, a sort or a search change. */
void processes_rebuild(task_manager_t *task_manager);
void processes_page_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const toolkit_rectangle_t *area);
/* Up, Down, Home, End, Delete and Esc; returns 1 when used. */
int  processes_key(task_manager_t *task_manager, const toolkit_key_t *key);

/* performance/performance.c */
/* The device tiles are a radio group: Up and Down choose the device. */
void performance_page_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const toolkit_rectangle_t *area);

/* run_task/run_task.c: the "Create new task" dialog */
void run_task_open(task_manager_t *task_manager);
void run_task_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager);
/* Enter starts the command, Esc closes; returns 1 when used. */
int  run_task_key(task_manager_t *task_manager, const toolkit_key_t *key);
