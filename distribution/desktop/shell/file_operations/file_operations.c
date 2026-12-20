/* distribution/desktop/shell/file_operations/file_operations.c — recursive copy, move and delete with plain POSIX calls. */
#include "file_operations/file_operations.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define COPY_CHUNK          (64 * 1024)
#define DELETE_OPEN_FOLDERS 32
#define FREE_NAME_LIMIT     1000

static int contents_copy(int input, int output) {
    static char chunk[COPY_CHUNK];
    ssize_t length;
    while ((length = read(input, chunk, sizeof(chunk))) > 0)
        for (ssize_t written = 0; written < length;) {
            ssize_t part = write(output, chunk + written, (size_t)(length - written));
            if (part < 0) return -1;
            written += part;
        }
    return length < 0 ? -1 : 0;
}

static int regular_copy(const char *source, const char *target, mode_t mode) {
    int input = open(source, O_RDONLY | O_CLOEXEC);
    if (input < 0) return -1;
    int output = open(target, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 07777);
    if (output < 0) { close(input); return -1; }
    int result = contents_copy(input, output);
    if (close(output) < 0) result = -1;
    close(input);
    if (result < 0) unlink(target);
    return result;
}

static int folder_copy(const char *source, const char *target, mode_t mode) {
    if (mkdir(target, (mode & 07777) | S_IRWXU) < 0) return -1;
    DIR *folder = opendir(source);
    if (!folder) return -1;
    struct dirent *entry;
    int result = 0;
    while (result == 0 && (entry = readdir(folder))) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char from[FILE_PATH_CAPACITY], to[FILE_PATH_CAPACITY];
        if (snprintf(from, sizeof(from), "%s/%s", source, entry->d_name) >= (int)sizeof(from) ||
            snprintf(to, sizeof(to), "%s/%s", target, entry->d_name) >= (int)sizeof(to)) { errno = ENAMETOOLONG; result = -1; break; }
        result = file_copy(from, to);
    }
    closedir(folder);
    return result;
}

int file_copy(const char *source, const char *target) {
    struct stat status;
    if (lstat(source, &status) < 0) return -1;
    size_t length = strlen(source);
    if (S_ISDIR(status.st_mode) && strncmp(target, source, length) == 0 && target[length] == '/') { errno = EINVAL; return -1; }   /* into itself */
    if (S_ISDIR(status.st_mode)) return folder_copy(source, target, status.st_mode);
    if (S_ISLNK(status.st_mode)) {
        char link[FILE_PATH_CAPACITY];
        ssize_t size = readlink(source, link, sizeof(link) - 1);
        if (size < 0) return -1;
        link[size] = 0;
        return symlink(link, target);
    }
    if (S_ISREG(status.st_mode)) return regular_copy(source, target, status.st_mode);
    errno = ENOTSUP;
    return -1;
}

int file_move(const char *source, const char *target) {
    if (rename(source, target) == 0) return 0;
    if (errno != EXDEV) return -1;
    if (file_copy(source, target) < 0) return -1;
    return file_delete(source);
}

static int entry_delete(const char *path, const struct stat *status, int kind, struct FTW *walk) {
    (void)status; (void)walk;
    return kind == FTW_DP ? rmdir(path) : unlink(path);
}

int file_delete(const char *path) {
    return nftw(path, entry_delete, DELETE_OPEN_FOLDERS, FTW_DEPTH | FTW_PHYS);
}

/* Splits "photo.png" into "photo" and ".png" so the number goes before the extension. */
int file_free_name(const char *folder, const char *name, char *path, int capacity) {
    const char *dot = strrchr(name, '.');
    int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    for (int number = 1; number < FREE_NAME_LIMIT; number++) {
        int length = number == 1 ? snprintf(path, (size_t)capacity, "%s/%s", folder, name)
                                 : snprintf(path, (size_t)capacity, "%s/%.*s (%d)%s", folder, stem, name, number, name + stem);
        if (length >= capacity) return -1;
        struct stat status;
        if (lstat(path, &status) < 0 && errno == ENOENT) return 0;
    }
    return -1;
}
