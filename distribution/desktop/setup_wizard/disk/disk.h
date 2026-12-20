/* distribution/desktop/setup_wizard/disk/disk.h — the disks the Disk page shows and the plans it builds (docs/desktop/setup-wizard.md#disk-page). */
#pragma once
#include "setup_wizard.h"

#define SETUP_DISK_LIMIT            8
#define SETUP_DISK_TEXT_CAPACITY    64
#define SETUP_MEBIBYTE              (1024ull * 1024)
#define SETUP_GIBIBYTE_MEBIBYTES    1024ull
#define SETUP_ROOT_MINIMUM          (40 * SETUP_GIBIBYTE_MEBIBYTES)   /* "OcarinaOs needs at least 40 GB" */
#define SETUP_ESP_SIZE              512                               /* MiB, as ocarina-install's whole-disk layout */
#define SETUP_FAT32_MINIMUM         300                               /* MiB: 4 KiB clusters need 65525 of them */
#define SETUP_SWAP_MINIMUM          16                                /* MiB */
#define SETUP_DISK_PLAN_PATH        "/run/ocarina/disk-plan"

typedef enum {
    SETUP_BUS_NVME,
    SETUP_BUS_SATA,
    SETUP_BUS_USB,
    SETUP_BUS_VIRTIO,
} setup_bus_t;

typedef enum {
    SETUP_TABLE_NONE,                 /* empty, or a file system over the whole disk */
    SETUP_TABLE_GPT,
    SETUP_TABLE_MBR,
    SETUP_TABLE_ISO,                  /* an ISO 9660 image written to the disk */
} setup_table_t;

typedef enum {
    SETUP_DISK_USABLE,
    SETUP_DISK_BOOT_MEDIUM,           /* setup runs from it */
    SETUP_DISK_TOO_SMALL,
    SETUP_DISK_READ_ONLY,
} setup_disk_state_t;

typedef struct {
    char               name[SETUP_DISK_NAME_CAPACITY];      /* "nvme0n1" */
    char               model[SETUP_DISK_TEXT_CAPACITY];     /* /sys/block/<disk>/model */
    char               system[SETUP_DISK_TEXT_CAPACITY];    /* the first system found on it: "Windows", "Ubuntu 24.04 LTS" */
    uint64_t           bytes;
    setup_bus_t        bus;
    setup_table_t      table;
    setup_disk_state_t state;
    setup_filesystem_t whole_filesystem;                    /* a file system written over the whole disk, with SETUP_TABLE_NONE */
    uint64_t           usable_start, usable_end;            /* MiB where partitions may lie, end exclusive */
    int                partition_count;                     /* sorted by start; kept partitions of a plan */
    setup_partition_t  partitions[SETUP_PARTITION_LIMIT];
} setup_disk_t;

typedef struct {
    uint64_t start, size;             /* MiB */
} setup_region_t;

/* disk_scan.c: reads /sys/block, the partition tables, file system headers and mounted volumes; logs one line per disk. */
int setup_disks_scan(setup_disk_t *disks, int limit);
/* disk_probe.c: the file system at byte offset of an open disk; fills label and used (MiB, 0 if unknown). */
setup_filesystem_t setup_filesystem_probe(int descriptor, uint64_t offset, setup_partition_t *partition);
/* disk_probe.c: the systems and usage the kernel's automatic mount at /mnt/<device> shows. */
void setup_partition_inspect(setup_partition_t *partition, char *system, size_t capacity);

/* disk_text.c: "1 TB" (decimal, for disks) and "930 GB" (binary, for partitions, like Windows). */
void setup_disk_size_text(uint64_t bytes, char *text, size_t capacity);
void setup_partition_size_text(uint64_t mebibytes, char *text, size_t capacity);
const char *setup_bus_name(setup_bus_t bus);
const char *setup_filesystem_name(setup_filesystem_t filesystem);
/* "Windows · 410 GB used", "Data, NTFS · “Games”", "Empty", "Setup is running from it". */
void setup_disk_contents(const setup_disk_t *disk, char *text, size_t capacity);

/* disk_plan.c: the plans of the three methods and the checks Next waits for. */
/* The largest unpartitioned region of a GPT disk; size 0 when there is none. */
setup_region_t setup_disk_largest_free(const setup_disk_t *disk);
/* The partition with a system or the most data, the one "Install beside" names; NULL if the disk holds none. */
const setup_partition_t *setup_disk_main_partition(const setup_disk_t *disk);
/* MiB the free-space method needs besides OcarinaOs: an ESP when the disk has none. */
uint64_t setup_disk_free_space_overhead(const setup_disk_t *disk);
void setup_plan_free_space(setup_answers_t *answers, const setup_disk_t *disk);
void setup_plan_erase(setup_answers_t *answers, const setup_disk_t *disk);
/* The editor's starting point: every partition kept, nothing mounted. */
void setup_plan_existing(setup_answers_t *answers, const setup_disk_t *disk);
/* Why the manual plan cannot be installed yet ("Create a root partition ( / ) of at least 40 GB."); NULL when it can. */
const char *setup_plan_problem(const setup_partition_plan_t *plan, char *text, size_t capacity);
/* Keeps the plan sorted by start after a partition was added or moved. */
void setup_plan_sort(setup_partition_plan_t *plan);
/* The unpartitioned regions between the plan's partitions (deleted ones count as free); returns their count. */
int setup_plan_free_regions(const setup_partition_plan_t *plan, const setup_disk_t *disk, setup_region_t *regions, int limit);
/* Writes the plan for ocarina-install (docs/desktop/installer.md#partition-plan) and logs it as "[setup] plan: ..." lines. */
int setup_plan_write(const setup_answers_t *answers, const char *path);

#define SETUP_BAR_SEGMENT_LIMIT (2 * SETUP_PARTITION_LIMIT + 1)
#define SETUP_BAR_VISIBLE_FREE  200   /* free space under 1/200 of the disk (alignment gaps) is not drawn */

/* A partition bar of the Disk page (.partition-bar): the partitions in disk order, widths by size. */
typedef struct {
    toolkit_rectangle_t      area;
    const setup_disk_t      *disk;
    const setup_partition_t *partitions;   /* sorted by start; deleted ones are left out */
    int                      count;
    const setup_partition_t *selected;     /* NULL, or outlined in the accent colour */
    int                      erased;       /* faded and struck through: the "Now" bar of an erase */
} setup_partition_bar_t;

/* Where a piece of the bar was drawn, for clicks and the size handle. */
typedef struct {
    toolkit_rectangle_t      area;
    const setup_partition_t *partition;   /* NULL: free space */
    uint64_t                 start, size; /* MiB */
} setup_bar_segment_t;

/* disk_bar.c: draws the bar and fills placed (NULL: not needed, else SETUP_BAR_SEGMENT_LIMIT entries); returns the segment count. */
int setup_partition_bar_draw(toolkit_canvas_t *canvas, const setup_partition_bar_t *bar, setup_bar_segment_t *placed);

/* page_disk.c: the disk of the last scan with this name, for the Summary page; NULL if it is gone. */
const setup_disk_t *setup_disk_find(const char *name);
