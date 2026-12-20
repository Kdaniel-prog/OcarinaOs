/* distribution/desktop/setup_wizard/account/account.c — the administrator account: user name rules, yescrypt hashing, password strength and the account files (docs/desktop/setup-wizard.md#account). */
#include "account.h"
#include "toolkit.h"
#include <crypt.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define USER_ID                 1000
#define ADMINISTRATOR_GROUP_ID  10     /* wheel */
#define SECONDS_PER_DAY         86400
#define SALT_RANDOM_BYTES       32
#define ACCOUNT_TEXT_CAPACITY   1024
#define PATH_CAPACITY           160
#define PUBLIC_FILE_MODE        0644
#define SECRET_FILE_MODE        0600
#define DIRECTORY_MODE          0755
#define HOME_MODE               0750
#define HOME_DIRECTORY          "/home"
#define ACCOUNTS_DIRECTORY      "/var/lib/ocarina/accounts"
#define POOL_LOWER              26
#define POOL_UPPER              26
#define POOL_DIGITS             10
#define POOL_SYMBOLS            33
#define POOL_OTHER              64     /* letters outside ASCII, such as á or ő */
#define WEAK_BITS               28.0
#define FAIR_BITS               45.0
#define STRONG_BITS             72.0
#define UTF8_CONTINUATION_MASK  0xC0
#define UTF8_CONTINUATION       0x80
#define UTF8_TWO_BYTE_LEAD      0xC0
#define UTF8_THREE_BYTE_LEAD    0xE0
#define LATIN_TABLE_FIRST       0xC0
#define LATIN_TABLE_LAST        0x17F
#define ROMANIAN_COMMA_FIRST    0x218   /* Ș ș Ț ț */
#define ROMANIAN_COMMA_LAST     0x21B

/* ASCII base letters of U+00C0..U+017F (Latin-1 Supplement letters and Latin Extended-A); '.' has none. */
static const char latin_base_letters[] =
    "AAAAAAACEEEEIIIIDNOOOOO.OUUUUYTs" "aaaaaaaceeeeiiiidnooooo.ouuuuyty"
    "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGg" "GgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlL"
    "lLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSs" "SsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";

static const char *const picture_names[SETUP_PICTURE_COUNT] = {
    "initials", "planet", "star", "paw_print", "food", "paint_brush", "book", "video", "file",
};

/* Accounts and groups the system owns, sorted for bsearch. */
static const char *const reserved_names[] = {
    "adm", "admin", "administrator", "audio", "backup", "bin", "daemon", "games", "input", "irc", "list", "lp", "mail",
    "man", "news", "nobody", "nogroup", "operator", "proxy", "render", "root", "shadow", "sudo", "sync", "sys",
    "users", "uucp", "video", "wheel", "www-data",
};

/* The home folder this run created, so a renamed account does not leave an empty one behind. */
static char created_home[PATH_CAPACITY];

static int name_compare(const void *key, const void *element) {
    return strcmp(key, *(const char *const *)element);
}

setup_user_name_check_t setup_user_name_check(const char *user_name) {
    size_t length = strlen(user_name);
    if (length == 0) return SETUP_USER_NAME_EMPTY;
    if (length >= SETUP_USER_NAME_CAPACITY || user_name[0] < 'a' || user_name[0] > 'z') return SETUP_USER_NAME_INVALID;
    for (const char *character = user_name; *character; character++)
        if (!((*character >= 'a' && *character <= 'z') || (*character >= '0' && *character <= '9') || *character == '-' || *character == '_'))
            return SETUP_USER_NAME_INVALID;
    if (bsearch(user_name, reserved_names, sizeof(reserved_names) / sizeof(reserved_names[0]), sizeof(reserved_names[0]), name_compare))
        return SETUP_USER_NAME_RESERVED;
    return SETUP_USER_NAME_VALID;
}

/* Decodes one UTF-8 character of at most three bytes; returns its length (1 for a broken byte). */
static int utf8_decode(const char *text, unsigned *code_point) {
    const unsigned char *bytes = (const unsigned char *)text;
    if (bytes[0] < UTF8_CONTINUATION) { *code_point = bytes[0]; return 1; }
    if ((bytes[0] & 0xE0) == UTF8_TWO_BYTE_LEAD && (bytes[1] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) {
        *code_point = ((bytes[0] & 0x1Fu) << 6) | (bytes[1] & 0x3Fu);
        return 2;
    }
    if ((bytes[0] & 0xF0) == UTF8_THREE_BYTE_LEAD && (bytes[1] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION &&
        (bytes[2] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) {
        *code_point = ((bytes[0] & 0x0Fu) << 12) | ((bytes[1] & 0x3Fu) << 6) | (bytes[2] & 0x3Fu);
        return 3;
    }
    *code_point = 0;
    return 1;
}

/* The lower-case ASCII letter or digit of a character, or 0 when it has none (a space, a hyphen, a Cyrillic letter). */
static char ascii_base(unsigned code_point) {
    char letter = 0;
    if (code_point < UTF8_CONTINUATION) letter = (char)code_point;
    else if (code_point >= LATIN_TABLE_FIRST && code_point <= LATIN_TABLE_LAST) letter = latin_base_letters[code_point - LATIN_TABLE_FIRST];
    else if (code_point >= ROMANIAN_COMMA_FIRST && code_point <= ROMANIAN_COMMA_LAST) letter = code_point < ROMANIAN_COMMA_FIRST + 2 ? 's' : 't';
    if (letter >= 'A' && letter <= 'Z') letter = (char)(letter - 'A' + 'a');
    return (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9') ? letter : 0;
}

/* The word the user name comes from: the first one, or the last when the family name comes first (Hungarian). */
static const char *given_name(const char *full_name, int family_name_first, size_t *length) {
    const char *start = full_name, *word = NULL;
    size_t word_length = 0;
    while (*start) {
        while (*start == ' ') start++;
        size_t span = strcspn(start, " ");
        if (span > 0) {
            word = start;
            word_length = span;
            if (!family_name_first) break;
        }
        start += span;
    }
    *length = word_length;
    return word;
}

void setup_user_name_suggest(const char *full_name, int family_name_first, char *user_name, size_t capacity) {
    size_t word_length, written = 0;
    const char *word = given_name(full_name, family_name_first, &word_length);
    for (size_t offset = 0; word && offset < word_length && written + 1 < capacity;) {
        unsigned code_point;
        offset += (size_t)utf8_decode(word + offset, &code_point);
        char letter = ascii_base(code_point);
        if (letter && (written > 0 || (letter >= 'a' && letter <= 'z'))) user_name[written++] = letter;
    }
    user_name[written] = 0;
}

/* Length times the bits per character of the character classes used; one repeated character is weak whatever its length. */
setup_strength_t setup_password_strength(const char *password) {
    int lower = 0, upper = 0, digit = 0, symbol = 0, other = 0, count = 0, distinct_first = 0;
    unsigned first;
    utf8_decode(password, &first);
    for (const char *character = password; *character; count++) {
        unsigned code_point;
        character += utf8_decode(character, &code_point);
        if (code_point != first) distinct_first = 1;
        if (code_point >= 'a' && code_point <= 'z') lower = POOL_LOWER;
        else if (code_point >= 'A' && code_point <= 'Z') upper = POOL_UPPER;
        else if (code_point >= '0' && code_point <= '9') digit = POOL_DIGITS;
        else if (code_point < UTF8_CONTINUATION) symbol = POOL_SYMBOLS;
        else other = POOL_OTHER;
    }
    if (count == 0) return SETUP_STRENGTH_NONE;
    if (!distinct_first) return SETUP_STRENGTH_WEAK;
    double bits = count * log2((double)(lower + upper + digit + symbol + other));
    return bits < WEAK_BITS ? SETUP_STRENGTH_WEAK : bits < FAIR_BITS ? SETUP_STRENGTH_FAIR : bits < STRONG_BITS ? SETUP_STRENGTH_STRONG
                                                                                             : SETUP_STRENGTH_VERY_STRONG;
}

int setup_password_hash(const char *password, char *hash, size_t capacity) {
    char random_bytes[SALT_RANDOM_BYTES], salt[CRYPT_GENSALT_OUTPUT_SIZE];
    struct crypt_data *data = calloc(1, sizeof(*data));
    int result = -1;
    hash[0] = 0;
    if (data && getrandom(random_bytes, sizeof(random_bytes), 0) == (ssize_t)sizeof(random_bytes) &&
        crypt_gensalt_rn("$y$", 0, random_bytes, sizeof(random_bytes), salt, sizeof(salt))) {
        const char *hashed = crypt_rn(password, salt, data, sizeof(*data));
        if (hashed && hashed[0] != '*' && strlen(hashed) < capacity) {
            memcpy(hash, hashed, strlen(hashed) + 1);
            result = 0;
        }
    }
    explicit_bzero(random_bytes, sizeof(random_bytes));
    if (data) explicit_bzero(data, sizeof(*data));
    free(data);
    return result;
}

/* GECOS and key=value values end at a newline; ':' and ',' would split the passwd fields. */
static void text_clean(const char *text, char *clean, size_t capacity) {
    size_t length = strlen(text) < capacity - 1 ? strlen(text) : capacity - 1;
    for (size_t index = 0; index < length; index++) clean[index] = strchr(":,\n\r", text[index]) ? ' ' : text[index];
    clean[length] = 0;
}

typedef struct {
    char   text[ACCOUNT_TEXT_CAPACITY];
    size_t length;
    int    overflow;
} account_text_t;

__attribute__((format(printf, 2, 3))) static void account_append(account_text_t *buffer, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int written = vsnprintf(buffer->text + buffer->length, sizeof(buffer->text) - buffer->length, format, arguments);
    va_end(arguments);
    if (written < 0 || (size_t)written >= sizeof(buffer->text) - buffer->length) { buffer->overflow = 1; return; }
    buffer->length += (size_t)written;
}

static int account_file_write(const char *path, const account_text_t *buffer, unsigned mode) {
    if (!buffer->overflow && setup_file_replace(path, buffer->text, buffer->length, mode) == 0) return 0;
    fprintf(stderr, "[setup] cannot save %s: %s\n", path, buffer->overflow ? "too long" : strerror(errno));
    return -1;
}

/* The only users: root (locked, no password), nobody, and the administrator with uid and gid 1000. */
static int user_files_write(const setup_account_t *account) {
    char gecos[SETUP_FULL_NAME_CAPACITY];
    const char *user = account->user_name;
    text_clean(account->full_name, gecos, sizeof(gecos));
    long days = (long)(time(NULL) / SECONDS_PER_DAY);
    account_text_t passwd = { .length = 0 }, shadow = { .length = 0 }, group = { .length = 0 };
    account_append(&passwd, "root:x:0:0:root:/root:/bin/sh\nnobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n");
    account_append(&passwd, "%s:x:%d:%d:%s:%s/%s:/bin/sh\n", user, USER_ID, USER_ID, gecos, HOME_DIRECTORY, user);
    account_append(&shadow, "root:!:%ld:0:99999:7:::\nnobody:!:%ld:0:99999:7:::\n", days, days);
    account_append(&shadow, "%s:%s:%ld:0:99999:7:::\n", user, account->password_hash, days);
    account_append(&group, "root:x:0:\nwheel:x:%d:%s\naudio:x:29:%s\nvideo:x:44:%s\ninput:x:101:%s\nrender:x:102:%s\n",
                   ADMINISTRATOR_GROUP_ID, user, user, user, user, user);
    account_append(&group, "nogroup:x:65534:\n%s:x:%d:\n", user, USER_ID);
    int result = account_file_write("/etc/shadow", &shadow, SECRET_FILE_MODE);
    if (account_file_write("/etc/passwd", &passwd, PUBLIC_FILE_MODE) < 0) result = -1;
    if (account_file_write("/etc/group", &group, PUBLIC_FILE_MODE) < 0) result = -1;
    explicit_bzero(&shadow, sizeof(shadow));
    return result;
}

static int directory_ensure(const char *path, unsigned mode) {
    return mkdir(path, mode) == 0 || errno == EEXIST ? 0 : -1;
}

/* /home/<user>, owned by the user and its group; the folder of an earlier name goes if it is still empty. */
static int home_create(const char *user_name) {
    char home[PATH_CAPACITY];
    snprintf(home, sizeof(home), "%s/%s", HOME_DIRECTORY, user_name);
    if (created_home[0] && strcmp(created_home, home) != 0) rmdir(created_home);
    if (directory_ensure(HOME_DIRECTORY, DIRECTORY_MODE) < 0 || directory_ensure(home, HOME_MODE) < 0 ||
        chown(home, USER_ID, USER_ID) < 0 || chmod(home, HOME_MODE) < 0) {
        fprintf(stderr, "[setup] cannot create %s: %s\n", home, strerror(errno));
        return -1;
    }
    snprintf(created_home, sizeof(created_home), "%s", home);
    return 0;
}

/* The picture file is scaled once per chosen file, not on every page change. */
static int picture_save(const setup_account_t *account, const char *path) {
    static char saved_source[SETUP_PICTURE_PATH_CAPACITY + PATH_CAPACITY];
    char source[sizeof(saved_source)];
    snprintf(source, sizeof(source), "%s>%s", account->picture_file, path);
    if (strcmp(source, saved_source) == 0) return 0;
    toolkit_image_t *image = toolkit_image_load(account->picture_file, SETUP_ACCOUNT_PICTURE_SIZE);
    int result = image ? toolkit_image_save(image, path) : -1;
    toolkit_image_close(image);
    if (result < 0) { fprintf(stderr, "[setup] cannot save the account picture %s\n", path); return -1; }
    snprintf(saved_source, sizeof(saved_source), "%s", source);
    return 0;
}

/* /var/lib/ocarina/accounts/<user>.conf (picture, password hint) and /etc/ocarina/sign-in.conf (automatic sign-in). */
static int sign_in_files_write(const setup_account_t *account) {
    char hint[SETUP_PASSWORD_HINT_CAPACITY], path[PATH_CAPACITY], picture[PATH_CAPACITY];
    text_clean(account->password_hint, hint, sizeof(hint));
    account_text_t sign_in = { .length = 0 }, settings = { .length = 0 };
    account_append(&sign_in, "automatic_user=%s\n", account->automatic_sign_in ? account->user_name : "");
    account_append(&settings, "picture=%s\npassword_hint=%s\n", picture_names[account->picture], hint);
    snprintf(path, sizeof(path), "%s/%s.conf", ACCOUNTS_DIRECTORY, account->user_name);
    snprintf(picture, sizeof(picture), "%s/%s.png", ACCOUNTS_DIRECTORY, account->user_name);
    if (directory_ensure("/var", DIRECTORY_MODE) < 0 || directory_ensure("/var/lib", DIRECTORY_MODE) < 0 ||
        directory_ensure("/var/lib/ocarina", DIRECTORY_MODE) < 0 || directory_ensure(ACCOUNTS_DIRECTORY, DIRECTORY_MODE) < 0) {
        fprintf(stderr, "[setup] cannot create %s: %s\n", ACCOUNTS_DIRECTORY, strerror(errno));
        return -1;
    }
    int result = account_file_write("/etc/ocarina/sign-in.conf", &sign_in, PUBLIC_FILE_MODE);
    if (account_file_write(path, &settings, PUBLIC_FILE_MODE) < 0) result = -1;
    if (account->picture == SETUP_PICTURE_FILE) { if (picture_save(account, picture) < 0) result = -1; }
    else unlink(picture);
    return result;
}

int setup_account_save(const setup_account_t *account) {
    if (setup_user_name_check(account->user_name) != SETUP_USER_NAME_VALID || !account->password_hash[0]) return 0;
    int result = user_files_write(account);
    if (home_create(account->user_name) < 0) result = -1;
    if (sign_in_files_write(account) < 0) result = -1;
    if (result == 0) printf("[setup] account %s saved\n", account->user_name);
    return result;
}
