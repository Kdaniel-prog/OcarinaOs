/* distribution/installer/plan.h — the partition plan ocarina-install carries out (docs/desktop/installer.md#partition-plan). */
#pragma once
#include <stdint.h>

#define PLAN_PATH_CAPACITY     64
#define PLAN_LABEL_CAPACITY    37      /* a GPT name holds 36 characters */
#define PLAN_OPERATION_LIMIT   32
#define PLAN_SIZE_REST         0       /* size=rest: up to the next partition or the end of the disk */

typedef enum {
    PLAN_CREATE,                       /* a new partition in free space, formatted */
    PLAN_FORMAT,                       /* an existing partition, formatted again: its data is lost */
    PLAN_USE,                          /* an existing partition mounted with its data */
    PLAN_DELETE,
} plan_action_t;

typedef enum {
    PLAN_FILESYSTEM_KEEP,
    PLAN_FILESYSTEM_EXT4,
    PLAN_FILESYSTEM_FAT32,
    PLAN_FILESYSTEM_SWAP,
} plan_filesystem_t;

typedef enum {
    PLAN_MOUNT_NONE,
    PLAN_MOUNT_ROOT,
    PLAN_MOUNT_HOME,
    PLAN_MOUNT_EFI,
} plan_mount_t;

typedef struct {
    plan_action_t     action;
    uint32_t          number;          /* the GPT entry number; a created partition gets the first free one */
    uint64_t          start, size;     /* MiB from the start of the disk; create only */
    plan_filesystem_t filesystem;
    plan_mount_t      mount;
    char              label[PLAN_LABEL_CAPACITY];
} plan_operation_t;

typedef struct {
    char             disk[PLAN_PATH_CAPACITY];
    int              new_table;        /* a new, empty GPT replaces whatever the disk holds */
    int              erase;            /* the user agreed that data is lost (erase=yes or --erase) */
    int              configured;       /* --configured: the copy leaves out the setup service, as the wizard already ran */
    uint32_t         operation_count;
    plan_operation_t operations[PLAN_OPERATION_LIMIT];
} plan_t;

/* Reads a plan file and checks the rules that need no disk; logs the reason and returns -1 when it is not valid. */
int plan_read(const char *path, plan_t *plan);
/* The plan of the command-line mode: a new GPT with a 512 MiB ESP and an ext4 root over the rest. */
int plan_whole_disk(plan_t *plan, const char *disk);
/* 1 when carrying out the plan deletes data that is on the disk now (besides an old partition table). */
int plan_destroys_data(const plan_t *plan);
/* The operation that mounts at the mount point, or NULL. */
const plan_operation_t *plan_find_mount(const plan_t *plan, plan_mount_t mount);
