/* kernel/core/boot_parameters.c — parses the kernel command line of the Limine boot entry (see docs/kernel/boot.md). */
#include "boot_parameters.h"
#include "hal/platform/limine/limine_requests.h"
#include "hal/platform/serial.h"
#include "core/log/log.h"
#include <stddef.h>

#define COMMAND_LINE_SIZE 512   /* Linux allows 2048 on x86; our entries use a few words */
#define WORD_SIZE         128
#define RAMOOPS_PREFIX    "ramoops."   /* read by kernel/vfs/pstore/backends/pstore_ram.c through boot_parameters_integer */

boot_parameters_t boot_parameters;
static char command_line[COMMAND_LINE_SIZE];   /* the bootloader's copy lives in reclaimable memory */
static char init_path_storage[WORD_SIZE];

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

static int word_end(char character) { return character == '\0' || character == ' '; }

static int digit_value(char character, int base) {
    int digit = character >= '0' && character <= '9' ? character - '0' :
                character >= 'a' && character <= 'f' ? character - 'a' + 10 :
                character >= 'A' && character <= 'F' ? character - 'A' + 10 : base;
    return digit < base ? digit : -1;
}

/* Start of the value after "key=" in the command line, or NULL. */
static const char *value_find(const char *key) {
    const char *word = command_line;
    while (*word) {
        while (*word == ' ') word++;
        const char *text = word, *wanted = key;
        while (*wanted && *text == *wanted) { text++; wanted++; }
        if (!*wanted && *text == '=') return text + 1;
        while (!word_end(*word)) word++;
    }
    return NULL;
}

const char *boot_parameters_text(void) { return command_line; }

int boot_parameters_string(const char *key, char *buffer, uint64_t capacity) {
    const char *text = value_find(key);
    if (!text || !capacity) return -1;
    uint64_t length = 0;
    for (; !word_end(text[length]); length++) {
        if (length + 1 >= capacity) return -1;
        buffer[length] = text[length];
    }
    buffer[length] = '\0';
    return 0;
}

int boot_parameters_has(const char *key, const char *value) {
    const char *text = value_find(key);
    if (!text) return 0;
    while (*value && *text == *value) { text++; value++; }
    return !*value && word_end(*text);
}

int64_t boot_parameters_integer(const char *key, int64_t default_value) {
    const char *text = value_find(key);
    if (!text) return default_value;
    int negative = *text == '-';
    if (negative) text++;
    int base = 10;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) { base = 16; text += 2; }
    if (word_end(*text)) return default_value;
    uint64_t value = 0;
    for (; !word_end(*text); text++) {
        int digit = digit_value(*text, base);
        if (digit < 0) return default_value;
        value = value * (uint64_t)base + (uint64_t)digit;
    }
    return negative ? -(int64_t)value : (int64_t)value;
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

static int text_starts_with(const char *text, const char *prefix) {
    while (*prefix && *text == *prefix) { text++; prefix++; }
    return !*prefix;
}

static const char *init_path_copy(const char *value) {
    uint64_t length = 0;
    while (value[length] && length + 1 < sizeof(init_path_storage)) { init_path_storage[length] = value[length]; length++; }
    init_path_storage[length] = '\0';
    return init_path_storage;
}

/* name=value words; returns 0 for an unknown name. */
static int parse_assignment(const char *name, const char *value) {
    if (text_equal(name, "loglevel")) log_set_console_level((uint32_t)boot_parameters_integer("loglevel", LOG_CONSOLE_ALL));
    else if (text_equal(name, "panic")) boot_parameters.panic_reboot_seconds = boot_parameters_integer("panic", 0);
    else if (text_equal(name, "init")) boot_parameters.init_path = init_path_copy(value);
    else if (text_equal(name, "root")) report_root_device(value);
    else if (text_equal(name, "ocarina.drm")) boot_parameters.linux_graphics = text_equal(value, "linux");
    else if (!text_equal(name, "ocarina.self_test") && !text_equal(name, "libata.force") && !text_starts_with(name, RAMOOPS_PREFIX)) return 0;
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

int boot_parameters_self_test(const char *name) { return boot_parameters_has("ocarina.self_test", name); }

void boot_parameters_parse(void) {
    const struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    const char *source = response && response->kernel_file ? response->kernel_file->cmdline : "";
    uint64_t length = 0;
    while (source[length] && length + 1 < COMMAND_LINE_SIZE) { command_line[length] = source[length]; length++; }
    command_line[length] = '\0';
    serial_puts("[BOOT] command line: ");
    serial_puts(command_line);
    serial_puts("\n");
    for (const char *cursor = command_line; *cursor;) {
        while (*cursor == ' ') cursor++;
        char word[WORD_SIZE];
        uint64_t word_length = 0;
        while (!word_end(*cursor)) {
            if (word_length + 1 < sizeof(word)) word[word_length++] = *cursor;
            cursor++;
        }
        word[word_length] = '\0';
        if (word_length) parse_word(word);
    }
}
