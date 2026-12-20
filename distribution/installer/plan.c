/* distribution/installer/plan.c — reads a partition plan file and checks the rules that need no disk (docs/desktop/installer.md#partition-plan). */
#include "plan.h"
#include "runtime.h"
#include "system.h"

#define PLAN_TEXT_CAPACITY      8192
#define WORD_CAPACITY           64
#define ESP_SIZE_MEBIBYTES      512
#define FIRST_MEBIBYTE          1
#define ENTRY_NUMBER_MAXIMUM    128
#define DECIMAL_BASE            10
#define ESP_LABEL               "OCARINA ESP"
#define ROOT_LABEL              "ocarina"

static char plan_text[PLAN_TEXT_CAPACITY];

typedef struct {
    const char *name;
    int         value;
} plan_word_t;

static const plan_word_t actions[] = {
    { "create", PLAN_CREATE }, { "format", PLAN_FORMAT }, { "use", PLAN_USE }, { "delete", PLAN_DELETE },
};
static const plan_word_t filesystems[] = {
    { "ext4", PLAN_FILESYSTEM_EXT4 }, { "fat32", PLAN_FILESYSTEM_FAT32 }, { "swap", PLAN_FILESYSTEM_SWAP },
};
static const plan_word_t mounts[] = {
    { "/", PLAN_MOUNT_ROOT }, { "/home", PLAN_MOUNT_HOME }, { "/boot/efi", PLAN_MOUNT_EFI }, { "none", PLAN_MOUNT_NONE },
};

#define WORD_COUNT(table) ((int)(sizeof(table) / sizeof(table[0])))

static int plan_error(const char *reason, const char *line) {
    log_line_t message;
    log_line_begin(&message, "[installer] FAILED: plan: ");
    log_line_add(&message, reason);
    if (line) { log_line_add(&message, ": "); log_line_add(&message, line); }
    log_line_emit(&message);
    return -1;
}

static int word_find(const plan_word_t *table, int count, const char *word) {
    for (int index = 0; index < count; index++) if (text_equal(table[index].name, word)) return table[index].value;
    return -1;
}

static int number_parse(const char *text, uint64_t *value) {
    if (!*text) return -1;
    uint64_t result = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9' || result > UINT64_MAX / DECIMAL_BASE) return -1;
        result = result * DECIMAL_BASE + (uint64_t)(*text - '0');
    }
    *value = result;
    return 0;
}

/* Copies the next space-separated word; returns the rest of the line. */
static const char *word_take(const char *cursor, char *word) {
    uint64_t length = 0;
    while (*cursor == ' ') cursor++;
    while (*cursor && *cursor != ' ') {
        if (length + 1 < WORD_CAPACITY) word[length++] = *cursor;
        cursor++;
    }
    word[length] = '\0';
    return cursor;
}

/* key=value: points value at the text after '='; 0 when the word has no '='. */
static int field_split(char *word, const char **value) {
    for (char *cursor = word; *cursor; cursor++)
        if (*cursor == '=') { *cursor = '\0'; *value = cursor + 1; return 1; }
    return 0;
}

static int field_apply(plan_operation_t *operation, const char *key, const char *value) {
    int found;
    if (text_equal(key, "start")) return number_parse(value, &operation->start);
    if (text_equal(key, "size")) return text_equal(value, "rest") ? (operation->size = PLAN_SIZE_REST, 0) : number_parse(value, &operation->size);
    if (text_equal(key, "filesystem")) {
        if ((found = word_find(filesystems, WORD_COUNT(filesystems), value)) < 0) return -1;
        operation->filesystem = (plan_filesystem_t)found;
        return 0;
    }
    if (text_equal(key, "mount")) {
        if ((found = word_find(mounts, WORD_COUNT(mounts), value)) < 0) return -1;
        operation->mount = (plan_mount_t)found;
        return 0;
    }
    return -1;
}

/* "create start=1 size=512 filesystem=fat32 mount=/boot/efi label=OCARINA ESP": the label takes the rest of the line. */
static int operation_parse(plan_t *plan, int action, const char *cursor) {
    if (plan->operation_count >= PLAN_OPERATION_LIMIT) return -1;
    plan_operation_t *operation = &plan->operations[plan->operation_count];
    *operation = (plan_operation_t){ .action = (plan_action_t)action };
    char word[WORD_CAPACITY];
    if (action != PLAN_CREATE) {
        uint64_t number;
        cursor = word_take(cursor, word);
        if (number_parse(word, &number) < 0 || number < 1 || number > ENTRY_NUMBER_MAXIMUM) return -1;
        operation->number = (uint32_t)number;
    }
    for (;;) {
        while (*cursor == ' ') cursor++;
        if (!*cursor) break;
        if (text_starts_with(cursor, "label=")) {
            operation->label[0] = '\0';
            if (text_append(operation->label, PLAN_LABEL_CAPACITY, cursor + text_length("label=")) < 0) return -1;
            break;
        }
        const char *value;
        cursor = word_take(cursor, word);
        if (!field_split(word, &value) || field_apply(operation, word, value) < 0) return -1;
    }
    plan->operation_count++;
    return 0;
}

static int line_parse(plan_t *plan, const char *line) {
    char word[WORD_CAPACITY];
    const char *rest = word_take(line, word), *value;
    if (!word[0] || word[0] == '#') return 0;
    int action = word_find(actions, WORD_COUNT(actions), word);
    if (action >= 0) return operation_parse(plan, action, rest);
    if (!field_split(word, &value)) return -1;
    if (text_equal(word, "disk")) { plan->disk[0] = '\0'; return text_starts_with(value, "/dev/") ? text_append(plan->disk, PLAN_PATH_CAPACITY, value) : -1; }
    if (text_equal(word, "table")) { plan->new_table = text_equal(value, "new"); return plan->new_table || text_equal(value, "keep") ? 0 : -1; }
    if (text_equal(word, "erase")) { plan->erase = text_equal(value, "yes"); return 0; }
    return -1;
}

static int text_parse(plan_t *plan, char *text) {
    for (char *line = text; *line;) {
        char *end = line;
        while (*end && *end != '\n') end++;
        char separator = *end;
        *end = '\0';
        if (line_parse(plan, line) < 0) return plan_error("cannot read the line", line);
        if (!separator) break;
        line = end + 1;
    }
    return 0;
}

const plan_operation_t *plan_find_mount(const plan_t *plan, plan_mount_t mount) {
    for (uint32_t index = 0; index < plan->operation_count; index++)
        if (plan->operations[index].action != PLAN_DELETE && plan->operations[index].mount == mount) return &plan->operations[index];
    return NULL;
}

static int mount_count(const plan_t *plan, plan_mount_t mount) {
    int count = 0;
    for (uint32_t index = 0; index < plan->operation_count; index++)
        count += plan->operations[index].action != PLAN_DELETE && plan->operations[index].mount == mount;
    return count;
}

/* The rules of one operation on its own: what each action needs, which file system fits which mount point. */
static const char *operation_problem(const plan_t *plan, const plan_operation_t *operation) {
    int formats = operation->action == PLAN_CREATE || operation->action == PLAN_FORMAT;
    if (plan->new_table && operation->action != PLAN_CREATE) return "a new partition table only takes create lines";
    if (formats && operation->filesystem == PLAN_FILESYSTEM_KEEP) return "create and format need filesystem=";
    if (!formats && operation->filesystem != PLAN_FILESYSTEM_KEEP) return "use and delete take no filesystem=";
    if (operation->action == PLAN_CREATE && operation->start < FIRST_MEBIBYTE) return "create needs start= of at least 1 MiB";
    if (operation->action == PLAN_DELETE && operation->mount != PLAN_MOUNT_NONE) return "delete takes no mount=";
    if (operation->mount == PLAN_MOUNT_ROOT && (!formats || operation->filesystem != PLAN_FILESYSTEM_EXT4)) return "/ must be a new ext4 file system";
    if (operation->mount == PLAN_MOUNT_EFI && formats && operation->filesystem != PLAN_FILESYSTEM_FAT32) return "/boot/efi must be FAT32";
    if (operation->mount == PLAN_MOUNT_HOME && formats && operation->filesystem != PLAN_FILESYSTEM_EXT4) return "/home must be ext4";
    if (operation->filesystem == PLAN_FILESYSTEM_SWAP && operation->mount != PLAN_MOUNT_NONE) return "swap takes no mount point";
    return NULL;
}

static const char *plan_problem(const plan_t *plan) {
    if (!plan->disk[0]) return "no disk= line";
    for (uint32_t index = 0; index < plan->operation_count; index++) {
        const char *problem = operation_problem(plan, &plan->operations[index]);
        if (problem) return problem;
        for (uint32_t other = 0; other < index; other++)
            if (plan->operations[index].number && plan->operations[index].number == plan->operations[other].number) return "a partition number is named twice";
    }
    if (mount_count(plan, PLAN_MOUNT_ROOT) != 1) return "exactly one partition must be mounted at /";
    if (mount_count(plan, PLAN_MOUNT_EFI) != 1) return "exactly one partition must be mounted at /boot/efi";
    if (mount_count(plan, PLAN_MOUNT_HOME) > 1) return "only one partition can be mounted at /home";
    return NULL;
}

int plan_read(const char *path, plan_t *plan) {
    *plan = (plan_t){0};
    int64_t descriptor = system_open(path, OPEN_READ_ONLY, 0);
    if (descriptor < 0) return plan_error("cannot open", path);
    int64_t length = system_read((int)descriptor, plan_text, sizeof(plan_text) - 1);
    system_close((int)descriptor);
    if (length < 0) return plan_error("cannot read", path);
    plan_text[length] = '\0';
    if (text_parse(plan, plan_text) < 0) return -1;
    const char *problem = plan_problem(plan);
    return problem ? plan_error(problem, NULL) : 0;
}

int plan_whole_disk(plan_t *plan, const char *disk) {
    *plan = (plan_t){ .new_table = 1, .operation_count = 2 };
    plan->operations[0] = (plan_operation_t){ PLAN_CREATE, 0, FIRST_MEBIBYTE, ESP_SIZE_MEBIBYTES, PLAN_FILESYSTEM_FAT32, PLAN_MOUNT_EFI, ESP_LABEL };
    plan->operations[1] = (plan_operation_t){ PLAN_CREATE, 0, FIRST_MEBIBYTE + ESP_SIZE_MEBIBYTES, PLAN_SIZE_REST, PLAN_FILESYSTEM_EXT4, PLAN_MOUNT_ROOT, ROOT_LABEL };
    return text_append(plan->disk, PLAN_PATH_CAPACITY, disk);
}

int plan_destroys_data(const plan_t *plan) {
    for (uint32_t index = 0; index < plan->operation_count; index++)
        if (plan->operations[index].action == PLAN_FORMAT || plan->operations[index].action == PLAN_DELETE) return 1;
    return 0;
}
