/* distribution/desktop/shell/session/session.h — the signed-in user: name, home folder and account picture (docs/desktop/shell.md#session). */
#pragma once

#define SESSION_TEXT_CAPACITY 128
#define SESSION_PATH_CAPACITY 256

typedef struct {
    char user_name[SESSION_TEXT_CAPACITY];    /* "anna"; empty on the live system before setup made an account */
    char full_name[SESSION_TEXT_CAPACITY];    /* "Kovacs Anna", or "Ocarina User" */
    char initials[8];                          /* "KA", drawn when there is no picture */
    char home[SESSION_PATH_CAPACITY];         /* "/home/anna", or "/" */
    char picture[SESSION_PATH_CAPACITY];      /* the account picture PNG, empty: none */
} session_user_t;

/* The first account the setup wizard made (uid 1000 and up in /etc/passwd), or the live system's stand-in. */
void session_user_read(session_user_t *user);
/* "<home>/<name>" into path, for the standard folders (Documents, Downloads). */
void session_home_path(const session_user_t *user, const char *name, char *path, int capacity);
