/* distribution/desktop/shell/session/session.c — the user from /etc/passwd and the setup wizard's account files. */
#include "session.h"
#include <ctype.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FIRST_USER_ID     1000
#define ACCOUNTS_DIRECTORY "/var/lib/ocarina/accounts"
#define LIVE_USER_NAME    "Ocarina User"
#define UTF8_CONTINUATION_MASK 0xC0
#define UTF8_CONTINUATION      0x80

/* The first letter (a whole UTF-8 character) of the first two words. */
static void initials_make(const char *name, char *initials, size_t capacity) {
    size_t length = 0;
    int words = 0;
    for (const char *cursor = name; *cursor && words < 2; cursor++) {
        if (*cursor == ' ' || (cursor != name && cursor[-1] != ' ')) continue;
        size_t size = 1;
        while (((unsigned char)cursor[size] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) size++;
        if (length + size >= capacity) break;
        memcpy(initials + length, cursor, size);
        if (size == 1) initials[length] = (char)toupper((unsigned char)initials[length]);
        length += size;
        words++;
    }
    initials[length] = 0;
}

void session_user_read(session_user_t *user) {
    *user = (session_user_t){ .full_name = LIVE_USER_NAME, .home = "/" };
    struct passwd *entry;
    setpwent();
    while ((entry = getpwent()))
        if (entry->pw_uid >= FIRST_USER_ID && entry->pw_uid < 65534) break;
    if (entry) {
        snprintf(user->user_name, sizeof(user->user_name), "%s", entry->pw_name);
        snprintf(user->full_name, sizeof(user->full_name), "%s", entry->pw_gecos && entry->pw_gecos[0] ? entry->pw_gecos : entry->pw_name);
        snprintf(user->home, sizeof(user->home), "%s", entry->pw_dir);
        snprintf(user->picture, sizeof(user->picture), "%s/%s.png", ACCOUNTS_DIRECTORY, entry->pw_name);
        if (access(user->picture, R_OK) != 0) user->picture[0] = 0;
    }
    endpwent();
    initials_make(user->full_name, user->initials, sizeof(user->initials));
}

void session_home_path(const session_user_t *user, const char *name, char *path, int capacity) {
    int root = strcmp(user->home, "/") == 0;
    snprintf(path, (size_t)capacity, "%s/%s", root ? "" : user->home, name);
}
