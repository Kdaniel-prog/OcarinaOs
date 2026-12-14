/* kernel/core/boot_parameters.c — parses the kernel command line of the Limine boot entry (see docs/boot.md). */
#include "boot_parameters.h"
#include "platform/limine_requests.h"
#include "platform/serial.h"
#include "log.h"

#define COMMAND_LINE_SIZE 512   /* Linux allows 2048 on x86; our entries use a few words */

boot_parameters_t boot_parameters;
static char command_line[COMMAND_LINE_SIZE];   /* the bootloader's copy lives in reclaimable memory */

typedef struct {
    const char *name;
    int        *flag;
} boot_flag_t;

static const boot_flag_t boot_flags[] = {
    { "nosmp",     &boot_parameters.smp_disabled },
    { "nomodeset", &boot_parameters.mode_setting_disabled },
    { "noshim",    &boot_parameters.linux_drivers_disabled },
    { "recovery",  &boot_parameters.recovery },
};
#define BOOT_FLAG_COUNT (sizeof(boot_flags) / sizeof(boot_flags[0]))

static int text_equal(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

/* Signed decimal; anything that is not a number reads as 0, like Linux's simple_strtol on garbage. */
static int64_t parse_decimal(const char *text) {
    int negative = *text == '-';
    if (negative) text++;
    int64_t value = 0;
    while (*text >= '0' && *text <= '9') value = value * 10 + (*text++ - '0');
    return negative ? -value : value;
}

static int parse_flag(const char *word) {
    for (uint64_t index = 0; index < BOOT_FLAG_COUNT; index++) {
        if (!text_equal(word, boot_flags[index].name)) continue;
        *boot_flags[index].flag = 1;
        return 1;
    }
    return 0;
}

static void report_root_device(const char *device) {
    serial_puts("[BOOT] root=");
    serial_puts(device);
    serial_puts(": the root file system stays the ramfs until the installer (INST-1)\n");
}

/* name=value words; returns 0 for an unknown name. */
static int parse_assignment(const char *name, const char *value) {
    if (text_equal(name, "loglevel")) log_set_console_level((uint32_t)parse_decimal(value));
    else if (text_equal(name, "panic")) boot_parameters.panic_reboot_seconds = parse_decimal(value);
    else if (text_equal(name, "init")) boot_parameters.init_path = value;
    else if (text_equal(name, "root")) report_root_device(value);
    else if (text_equal(name, "ocarina.self_test")) boot_parameters.self_test = value;
    else return 0;
    return 1;
}

static void parse_word(char *word) {
    char *equals = word;
    while (*equals && *equals != '=') equals++;
    int known;
    if (*equals) {
        *equals = '\0';
        known = parse_assignment(word, equals + 1);
        *equals = '=';
    } else {
        known = parse_flag(word);
    }
    if (known) return;
    serial_puts("[BOOT] unknown parameter ignored: ");
    serial_puts(word);
    serial_puts("\n");
}

int boot_parameters_self_test(const char *name) {
    return boot_parameters.self_test && text_equal(boot_parameters.self_test, name);
}

void boot_parameters_parse(void) {
    const struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    const char *source = response && response->kernel_file ? response->kernel_file->cmdline : "";
    uint64_t length = 0;
    while (source[length] && length + 1 < COMMAND_LINE_SIZE) { command_line[length] = source[length]; length++; }
    command_line[length] = '\0';
    serial_puts("[BOOT] command line: ");
    serial_puts(command_line);
    serial_puts("\n");
    for (char *cursor = command_line; *cursor;) {
        while (*cursor == ' ') *cursor++ = '\0';
        if (!*cursor) break;
        char *word = cursor;
        while (*cursor && *cursor != ' ') cursor++;
        int at_end = *cursor == '\0';
        *cursor = '\0';
        parse_word(word);
        if (!at_end) cursor++;
    }
}
