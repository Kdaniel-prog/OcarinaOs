/* distribution/installer/installer.c — ocarina-install <disk> | --plan <file> | --from-command-line [--erase] [--configured] [--progress <fd>] [--power-off]: carries out a partition plan (docs/desktop/installer.md). */
#include "plan_install.h"
#include "progress.h"
#include "runtime.h"
#include "system.h"

#define COMMAND_LINE_CAPACITY 1024
#define COMMAND_LINE_FILE    "/proc/cmdline"
#define KEY_DISK             "ocarina.install="
#define KEY_ERASE            "ocarina.install.erase=yes"
#define EXIT_FAILURE_STATUS  1
#define SIGNAL_TERMINATE     15
#define INIT_PROCESS         1

typedef struct {
    char        disk[PLAN_PATH_CAPACITY];
    const char *plan_path;             /* --plan <file>; NULL: the whole-disk plan for disk */
    int         requested;
    int         erase;
    int         configured;            /* the setup wizard wrote the answers: the installed system does not start it again */
    int         power_off;
} installer_options_t;

static int disk_set(installer_options_t *options, const char *disk) {
    options->disk[0] = '\0';
    options->requested = 1;
    return text_append(options->disk, PLAN_PATH_CAPACITY, disk);
}

/* Reads the boot entry's words: ocarina.install=/dev/<disk> picks the disk, ocarina.install.erase=yes allows an overwrite. */
static int command_line_parse(installer_options_t *options) {
    char text[COMMAND_LINE_CAPACITY];
    int64_t descriptor = system_open(COMMAND_LINE_FILE, OPEN_READ_ONLY, 0);
    if (descriptor < 0) return -1;
    int64_t length = system_read((int)descriptor, text, sizeof(text) - 1);
    system_close((int)descriptor);
    if (length < 0) return -1;
    text[length] = '\0';
    for (char *word = text; *word;) {
        char *end = word;
        while (*end && *end != ' ' && *end != '\n') end++;
        char separator = *end;
        *end = '\0';
        if (text_starts_with(word, KEY_DISK) && disk_set(options, word + text_length(KEY_DISK)) < 0) return -1;
        if (text_equal(word, KEY_ERASE)) options->erase = 1;
        if (!separator) break;
        word = end + 1;
    }
    return 0;
}

/* --progress <fd>: the descriptor the progress stream goes to. */
static int progress_option(int argc, char **argv, int *index) {
    uint32_t descriptor;
    if (*index + 1 >= argc || text_parse_decimal(argv[*index + 1], &descriptor) < 0) return -1;
    (*index)++;
    progress_open((int)descriptor);
    return 0;
}

static int options_parse(int argc, char **argv, installer_options_t *options) {
    *options = (installer_options_t){0};
    int from_command_line = 0;
    int erase_flag = 0;
    for (int index = 1; index < argc; index++) {
        if (text_equal(argv[index], "--erase")) erase_flag = 1;
        else if (text_equal(argv[index], "--configured")) options->configured = 1;
        else if (text_equal(argv[index], "--progress")) { if (progress_option(argc, argv, &index) < 0) return -1; }
        else if (text_equal(argv[index], "--power-off")) options->power_off = 1;
        else if (text_equal(argv[index], "--from-command-line")) from_command_line = 1;
        else if (text_equal(argv[index], "--plan") && index + 1 < argc && !options->requested) { options->plan_path = argv[++index]; options->requested = 1; }
        else if (text_starts_with(argv[index], "/dev/") && !options->requested) { if (disk_set(options, argv[index]) < 0) return -1; }
        else return -1;
    }
    if (from_command_line && command_line_parse(options) < 0) return -1;
    if (erase_flag) options->erase = 1;
    return options->requested || from_command_line ? 0 : -1;
}

/* The plan file, or the command line's disk with the whole-disk layout; --erase allows a plan to delete data. */
static int plan_prepare(const installer_options_t *options, plan_t *plan) {
    if (options->plan_path ? plan_read(options->plan_path, plan) < 0 : plan_whole_disk(plan, options->disk) < 0) return -1;
    if (options->erase) plan->erase = 1;
    plan->configured = options->configured;
    return 0;
}

int program_main(int argc, char **argv);

int program_main(int argc, char **argv) {
    installer_options_t options;
    if (options_parse(argc, argv, &options) < 0) {
        log_message("usage: ocarina-install /dev/<disk> | --plan <file> | --from-command-line [--erase] [--configured] [--progress <fd>] [--power-off]");
        return EXIT_FAILURE_STATUS;
    }
    if (!options.requested) return 0;
    static plan_t plan;
    if (plan_prepare(&options, &plan) < 0 || plan_install(&plan) < 0) { progress_failed(log_last_failure()); return EXIT_FAILURE_STATUS; }
    progress_installed();
    if (options.power_off) system_kill(INIT_PROCESS, SIGNAL_TERMINATE);
    return 0;
}
