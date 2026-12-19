/* distribution/desktop/setup_wizard/answers.h — every answer of the setup wizard and the files they are saved to (docs/desktop/setup-wizard.md#answers). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SETUP_KEYBOARD_LAYOUT_CAPACITY 32
#define SETUP_TIME_ZONE_CAPACITY       64
#define SETUP_DISK_NAME_CAPACITY       16
#define SETUP_PARTITION_LIMIT          32
#define SETUP_DEVICE_CAPACITY          24   /* a disk name, "p" and a partition number */
#define SETUP_PARTITION_TEXT_CAPACITY  64

typedef enum {
    SETUP_TEXT_SIZE_STANDARD,         /* 100% */
    SETUP_TEXT_SIZE_LARGE,            /* 125%, the default */
    SETUP_TEXT_SIZE_EXTRA_LARGE,      /* 150% */
} setup_text_size_t;

/* The three eSpeak NG variants of the Text size and voice page, in its list order. */
typedef enum {
    SETUP_VOICE_CALM,                 /* "Anna": f1 */
    SETUP_VOICE_BRIGHT,               /* "Berta": f5 */
    SETUP_VOICE_DEEP,                 /* "Imre": m4 */
    SETUP_VOICE_COUNT,
} setup_voice_t;

/* The rest of the Text size and voice page, saved to /etc/ocarina/accessibility.conf. */
typedef struct {
    int           read_aloud;         /* focused controls are read aloud */
    setup_voice_t voice;
    float         speed;              /* 0.5 to 2.0; 1.0 is 175 words per minute */
    int           high_contrast, reduce_motion;
} setup_accessibility_t;

typedef enum {
    SETUP_EDITION_PERSONAL,
    SETUP_EDITION_WORK,               /* the Business edition (roadmap U9) */
} setup_edition_t;

#define SETUP_FULL_NAME_CAPACITY     96
#define SETUP_USER_NAME_CAPACITY     33   /* 32 characters, the useradd limit */
#define SETUP_PASSWORD_HASH_CAPACITY 128  /* crypt(3) output: "$y$" yescrypt is about 73 characters */
#define SETUP_PASSWORD_HINT_CAPACITY 96
#define SETUP_PICTURE_PATH_CAPACITY  256

/* Ask every time, Always allow, Never: the order of the privacy page's picker (docs/desktop/setup-wizard.md#privacy). */
typedef enum {
    SETUP_PERMISSION_ASK,
    SETUP_PERMISSION_ALLOW,
    SETUP_PERMISSION_NEVER,
} setup_permission_t;

typedef struct {
    setup_permission_t camera, microphone;
    int                location;          /* apps may ask for the location */
    int                ask_before_files;  /* a prompt before an app opens files, records the screen or reads contacts */
    int                error_reports;
} setup_privacy_t;

/* The account page; the password itself never leaves the page, only its crypt(3) hash (docs/desktop/setup-wizard.md#account). */
typedef struct {
    char full_name[SETUP_FULL_NAME_CAPACITY];
    char user_name[SETUP_USER_NAME_CAPACITY];
    char password_hash[SETUP_PASSWORD_HASH_CAPACITY];   /* empty until a password was typed twice */
    char password_hint[SETUP_PASSWORD_HINT_CAPACITY];
    int  automatic_sign_in;
    int  picture;                                       /* index into setup_account_pictures */
    char picture_file[SETUP_PICTURE_PATH_CAPACITY];     /* the chosen image file when picture is SETUP_PICTURE_FILE */
} setup_account_t;

/* How the Disk page installs (docs/desktop/setup-wizard.md#disk-answers). */
typedef enum {
    SETUP_DISK_METHOD_FREE_SPACE,     /* beside the systems and files on the disk, in its unpartitioned space */
    SETUP_DISK_METHOD_ERASE,          /* the whole disk: a new partition table, ESP and root */
    SETUP_DISK_METHOD_MANUAL,         /* the partition editor's plan */
} setup_disk_method_t;

typedef enum {
    SETUP_FILESYSTEM_NONE,            /* nothing found, or a partition without one (Microsoft reserved) */
    SETUP_FILESYSTEM_EXT4,            /* the first three are the ones the installer can create */
    SETUP_FILESYSTEM_FAT32,
    SETUP_FILESYSTEM_SWAP,
    SETUP_FILESYSTEM_FAT,             /* FAT12 or FAT16 */
    SETUP_FILESYSTEM_EXFAT,
    SETUP_FILESYSTEM_NTFS,
    SETUP_FILESYSTEM_ISO9660,
} setup_filesystem_t;

typedef enum {
    SETUP_MOUNT_NONE,
    SETUP_MOUNT_ROOT,                 /* / */
    SETUP_MOUNT_HOME,                 /* /home */
    SETUP_MOUNT_EFI,                  /* /boot/efi */
} setup_mount_t;

typedef enum {
    SETUP_PARTITION_KEEP,             /* an existing partition left as it is (mounted when mount is set) */
    SETUP_PARTITION_CREATE,
    SETUP_PARTITION_FORMAT,           /* an existing partition formatted again: its data is lost */
    SETUP_PARTITION_DELETE,
} setup_partition_action_t;

typedef enum {
    SETUP_PARTITION_DATA,
    SETUP_PARTITION_ESP,
    SETUP_PARTITION_MICROSOFT_RESERVED,
    SETUP_PARTITION_RECOVERY,
    SETUP_PARTITION_EXTENDED,         /* an MBR container of logical partitions */
} setup_partition_kind_t;

/* One partition of the plan: an existing one (number > 0) or a new one; sizes in MiB. */
typedef struct {
    setup_partition_action_t action;
    int                      number;                                  /* the partition number on the disk, 0 for a new one */
    uint64_t                 start, size;                             /* MiB from the start of the disk */
    setup_filesystem_t       filesystem;                              /* after the install */
    setup_filesystem_t       previous_filesystem;                     /* what is on it now */
    setup_mount_t            mount;
    setup_partition_kind_t   kind;
    uint64_t                 used;                                    /* MiB of data on it now: lost by FORMAT and DELETE */
    char                     device[SETUP_DEVICE_CAPACITY];           /* "nvme0n1p3"; empty for a new one */
    char                     name[SETUP_PARTITION_TEXT_CAPACITY];     /* "Windows (C:)", "EFI system partition", "OcarinaOs" */
    char                     label[SETUP_PARTITION_TEXT_CAPACITY];
} setup_partition_t;

/* What the installer does on the chosen disk, sorted by start; deleted partitions stay listed for the Summary. */
typedef struct {
    int               new_table;      /* a new GPT replaces everything on the disk */
    int               count;
    setup_partition_t partitions[SETUP_PARTITION_LIMIT];
} setup_partition_plan_t;

typedef enum {
    SETUP_DATE_FORMAT_YEAR_FIRST_DOTS,    /* 2026. 12. 12. (Hungary) */
    SETUP_DATE_FORMAT_ISO,                /* 2026-12-12 */
    SETUP_DATE_FORMAT_DAY_FIRST_DOTS,     /* 12.12.2026 */
    SETUP_DATE_FORMAT_DAY_FIRST_SLASHES,  /* 12/12/2026 */
    SETUP_DATE_FORMAT_DAY_FIRST_DASHES,   /* 12-12-2026 */
    SETUP_DATE_FORMAT_MONTH_FIRST,        /* 12/12/2026 (United States) */
    SETUP_DATE_FORMAT_COUNT,
} setup_date_format_t;

typedef struct {
    int               language;                                        /* index into setup_languages */
    char              keyboard_layout[SETUP_KEYBOARD_LAYOUT_CAPACITY]; /* layout table name; follows the language until chosen */
    char              keyboard_second_layout[SETUP_KEYBOARD_LAYOUT_CAPACITY];   /* "" or the layout Win+Space switches to */
    char              time_zone[SETUP_TIME_ZONE_CAPACITY];             /* IANA name; follows the language until chosen */
    setup_text_size_t text_size;
    setup_accessibility_t accessibility;
    setup_edition_t   edition;
    int               network_skipped;                                 /* "Skip for now" on the network page */
    setup_account_t   account;
    setup_privacy_t   privacy;
    unsigned          apps;                                            /* bit n: setup_apps[n] is installed at the first start */
    char              disk[SETUP_DISK_NAME_CAPACITY];                  /* "nvme0n1" in /dev; empty while no disk can take OcarinaOs */
    setup_disk_method_t disk_method;
    uint64_t          ocarina_size;                                    /* MiB for the root partition (free space and erase) */
    int               erase_confirmed;                                 /* "I understand, erase this disk" is ticked */
    setup_partition_plan_t partition_plan;                             /* kept current by the Disk page for every method */
    int               clock_automatic, time_zone_automatic, clock_24_hour;   /* /etc/ocarina/clock.conf */
    setup_date_format_t date_format;
} setup_answers_t;

/* The answers before the user changed anything: the first language and what it brings, Large text, personal use,
   the first internal disk and the recommended apps. */
void  setup_answers_initialize(setup_answers_t *answers);
/* Sets the keyboard layout and time zone the chosen language brings. */
void  setup_answers_follow_language(setup_answers_t *answers);
/* The window scale of the chosen text size. */
float setup_answers_scale(const setup_answers_t *answers);
/* Writes every answer file; returns 0, or -1 when one could not be written (the log names it). */
int   setup_answers_save(const setup_answers_t *answers);
/* Writes the file beside the old one with the mode and renames it over it, so a reader never sees half a file; 0 or -1. */
int   setup_file_replace(const char *path, const char *text, size_t length, unsigned mode);
