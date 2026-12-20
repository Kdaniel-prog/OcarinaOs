/* distribution/installer/tree.c — recursive copy over open, getdents64, read and write. */
#include "tree.h"
#include "runtime.h"
#include "system.h"

#define PATH_CAPACITY       1024
#define COPY_CHUNK_BYTES    (64 * 1024)
#define DIRECTORY_BUFFER    4096

static uint8_t copy_chunk[COPY_CHUNK_BYTES];

static int path_join(char *result, const char *directory, const char *name) {
    result[0] = '\0';
    if (text_append(result, PATH_CAPACITY, directory) < 0) return -1;
    if (!text_equal(directory, "/") && text_append(result, PATH_CAPACITY, "/") < 0) return -1;
    return text_append(result, PATH_CAPACITY, name);
}

static void failure_log(const char *what, const char *path) {
    log_line_t line;
    log_line_begin(&line, "[installer] cannot ");
    log_line_add(&line, what);
    log_line_add(&line, " ");
    log_line_add(&line, path);
    log_line_emit(&line);
}

/* copy is NULL for a single file, or the tree copy whose byte count and progress hook follow the chunks. */
static int data_copy(int from, int to, tree_copy_t *copy) {
    for (;;) {
        int64_t count = system_read(from, copy_chunk, COPY_CHUNK_BYTES);
        if (count < 0) return -1;
        if (count == 0) return 0;
        for (int64_t done = 0; done < count;) {
            int64_t written = system_write(to, copy_chunk + done, (uint64_t)(count - done));
            if (written <= 0) return -1;
            done += written;
        }
        if (!copy) continue;
        copy->bytes_copied += (uint64_t)count;
        if (copy->progress) copy->progress(copy);
    }
}

static int file_copy(const char *source, const char *destination, tree_copy_t *copy) {
    file_status_t status;
    if (system_lstat(source, &status) < 0) { failure_log("read", source); return -1; }
    int64_t from = system_open(source, OPEN_READ_ONLY, 0);
    if (from < 0) { failure_log("open", source); return -1; }
    int64_t to = system_open(destination, OPEN_WRITE_ONLY | OPEN_CREATE | OPEN_TRUNCATE, FILE_PERMISSION_MASK & (int)status.mode);
    int result = to < 0 ? -1 : data_copy((int)from, (int)to, copy);
    if (to >= 0) system_close((int)to);
    system_close((int)from);
    if (result < 0) failure_log("copy to", destination);
    return result;
}

int tree_file_copy(const char *source, const char *destination) {
    return file_copy(source, destination, NULL);
}

static int symlink_copy(const char *source, const char *destination) {
    char target[PATH_CAPACITY];
    int64_t length = system_readlink(source, target, sizeof(target) - 1);
    if (length < 0) { failure_log("read the link", source); return -1; }
    target[length] = '\0';
    if (system_symlink(target, destination) < 0) { failure_log("create the link", destination); return -1; }
    return 0;
}

static int is_skipped(const tree_copy_t *options, const char *path) {
    for (uint32_t index = 0; index < options->skipped_count; index++)
        if (text_equal(options->skipped[index], path)) return 1;
    return 0;
}

/* One directory to walk: visit runs for every entry but ".", ".." and the skipped paths, with the entry's full path. */
typedef struct {
    const char        *source;
    const tree_copy_t *options;
    int              (*visit)(const char *child, const char *name, void *context);
    void              *context;
} walk_t;

static int directory_walk(const walk_t *walk) {
    int64_t directory = system_open(walk->source, OPEN_READ_ONLY | OPEN_DIRECTORY, 0);
    if (directory < 0) { failure_log("open the directory", walk->source); return -1; }
    uint8_t buffer[DIRECTORY_BUFFER];
    int result = 0;
    while (result == 0) {
        int64_t count = system_getdents((int)directory, buffer, sizeof(buffer));
        if (count <= 0) { result = count < 0 ? -1 : 0; break; }
        for (int64_t offset = 0; result == 0 && offset < count;) {
            const directory_record_t *record = (const directory_record_t *)(buffer + offset);
            offset += record->record_length;
            if (text_equal(record->name, ".") || text_equal(record->name, "..")) continue;
            char child[PATH_CAPACITY];
            if (path_join(child, walk->source, record->name) < 0) result = -1;
            else if (!is_skipped(walk->options, child)) result = walk->visit(child, record->name, walk->context);
        }
    }
    system_close((int)directory);
    return result;
}

typedef struct {
    const char  *destination;
    tree_copy_t *options;
} copy_target_t;

static int entry_copy(const char *source, const char *destination, tree_copy_t *options);

static int child_copy(const char *child, const char *name, void *context) {
    const copy_target_t *target = context;
    char child_destination[PATH_CAPACITY];
    if (path_join(child_destination, target->destination, name) < 0) return -1;
    return entry_copy(child, child_destination, target->options);
}

static int directory_copy(const char *source, const char *destination, int mode, tree_copy_t *options) {
    int64_t made = system_mkdir(destination, mode);
    if (made < 0 && made != -ERROR_EXISTS) { failure_log("create the directory", destination); return -1; }
    if (system_chmod(destination, mode) < 0) { failure_log("set the mode of", destination); return -1; }
    copy_target_t target = { destination, options };
    return directory_walk(&(walk_t){ source, options, child_copy, &target });
}

static int entry_copy(const char *source, const char *destination, tree_copy_t *options) {
    file_status_t status;
    if (system_lstat(source, &status) < 0) { failure_log("read", source); return -1; }
    switch (status.mode & FILE_TYPE_MASK) {
    case FILE_TYPE_DIRECTORY: return directory_copy(source, destination, FILE_PERMISSION_MASK & (int)status.mode, options);
    case FILE_TYPE_SYMLINK:   return symlink_copy(source, destination);
    case FILE_TYPE_REGULAR:
        options->files_copied++;
        if (file_copy(source, destination, options) < 0) return -1;
        if (system_chmod(destination, FILE_PERMISSION_MASK & (int)status.mode) < 0) { failure_log("set the mode of", destination); return -1; }
        return 0;
    default:
        return 0;
    }
}

typedef struct {
    const tree_copy_t *options;
    uint64_t          *bytes;
} measure_t;

static int child_measure(const char *child, const char *name, void *context) {
    const measure_t *measure = context;
    file_status_t status;
    (void)name;
    if (system_lstat(child, &status) < 0) { failure_log("read", child); return -1; }
    if ((status.mode & FILE_TYPE_MASK) == FILE_TYPE_DIRECTORY) return directory_walk(&(walk_t){ child, measure->options, child_measure, context });
    if ((status.mode & FILE_TYPE_MASK) == FILE_TYPE_REGULAR) *measure->bytes += (uint64_t)status.size;
    return 0;
}

int tree_measure(const char *source, const tree_copy_t *options, uint64_t *bytes) {
    measure_t measure = { options, bytes };
    return directory_walk(&(walk_t){ source, options, child_measure, &measure });
}

int tree_copy(const char *source, const char *destination, tree_copy_t *options) {
    return directory_copy(source, destination, 0755, options);
}
