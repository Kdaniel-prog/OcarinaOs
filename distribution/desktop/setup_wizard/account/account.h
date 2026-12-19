/* distribution/desktop/setup_wizard/account/account.h — the administrator account: user name rules, password hashing and strength, the account files (docs/desktop/setup-wizard.md#account). */
#pragma once
#include "answers.h"

/* The pictures of the account page, in its grid order; the file picture comes last (picture=<name> in the account file). */
typedef enum {
    SETUP_PICTURE_INITIALS,
    SETUP_PICTURE_PLANET,
    SETUP_PICTURE_STAR,
    SETUP_PICTURE_PAW_PRINT,
    SETUP_PICTURE_FOOD,
    SETUP_PICTURE_PAINT_BRUSH,
    SETUP_PICTURE_BOOK,
    SETUP_PICTURE_VIDEO,
    SETUP_PICTURE_FILE,
    SETUP_PICTURE_COUNT,
} setup_picture_t;

typedef enum {
    SETUP_USER_NAME_VALID,
    SETUP_USER_NAME_EMPTY,
    SETUP_USER_NAME_INVALID,          /* not a lower-case letter first, then letters, digits, - and _ */
    SETUP_USER_NAME_RESERVED,         /* a system account or group: root, nobody, audio... */
} setup_user_name_check_t;

typedef enum {
    SETUP_STRENGTH_NONE,
    SETUP_STRENGTH_WEAK,
    SETUP_STRENGTH_FAIR,
    SETUP_STRENGTH_STRONG,
    SETUP_STRENGTH_VERY_STRONG,
} setup_strength_t;

#define SETUP_ACCOUNT_PICTURE_SIZE 256   /* pixels of the saved picture file */

setup_user_name_check_t setup_user_name_check(const char *user_name);
/* The user name a full name suggests: the given name in lower case without accents ("Kovács Anna", family name first, gives "anna"). */
void setup_user_name_suggest(const char *full_name, int family_name_first, char *user_name, size_t capacity);
/* The entropy estimate of docs/desktop/setup-wizard.md#account. */
setup_strength_t setup_password_strength(const char *password);
/* yescrypt with a random salt from getrandom; 0, or -1 (hash left empty). */
int  setup_password_hash(const char *password, char *hash, size_t capacity);
/* Writes /etc/passwd, /etc/shadow, /etc/group, the home folder and the sign-in and account files; nothing until the account is complete. */
int  setup_account_save(const setup_account_t *account);
