/* distribution/desktop/setup_wizard/disk/disk_plan.c — the partition plans of the Disk page and the plan file ocarina-install reads (docs/desktop/installer.md#partition-plan). */
#include "disk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLAN_LINE_CAPACITY 160
#define ESP_LABEL          "OCARINA ESP"
#define ROOT_LABEL         "OcarinaOs"

static int planned(const setup_partition_t *partition) {
    return partition->action != SETUP_PARTITION_DELETE;
}

static setup_region_t largest_gap(const setup_partition_t *partitions, int count, const setup_disk_t *disk) {
    setup_region_t best = { 0, 0 };
    uint64_t cursor = disk->usable_start;
    for (int index = 0; index <= count; index++) {
        uint64_t end = index < count ? partitions[index].start : disk->usable_end;
        if (index < count && !planned(&partitions[index])) continue;
        if (end > cursor && end - cursor > best.size) best = (setup_region_t){ cursor, end - cursor };
        if (index < count && partitions[index].start + partitions[index].size > cursor) cursor = partitions[index].start + partitions[index].size;
    }
    return best;
}

setup_region_t setup_disk_largest_free(const setup_disk_t *disk) {
    if (disk->table != SETUP_TABLE_GPT) return (setup_region_t){ 0, 0 };
    return largest_gap(disk->partitions, disk->partition_count, disk);
}

const setup_partition_t *setup_disk_main_partition(const setup_disk_t *disk) {
    const setup_partition_t *main = NULL;
    for (int index = 0; index < disk->partition_count; index++) {
        const setup_partition_t *partition = &disk->partitions[index];
        if (partition->kind != SETUP_PARTITION_DATA || partition->filesystem == SETUP_FILESYSTEM_NONE) continue;
        if (!main || partition->used > main->used || (partition->used == main->used && partition->size > main->size)) main = partition;
    }
    return main;
}

static const setup_partition_t *existing_esp(const setup_disk_t *disk) {
    for (int index = 0; index < disk->partition_count; index++)
        if (disk->partitions[index].kind == SETUP_PARTITION_ESP && disk->partitions[index].filesystem == SETUP_FILESYSTEM_FAT32) return &disk->partitions[index];
    return NULL;
}

uint64_t setup_disk_free_space_overhead(const setup_disk_t *disk) {
    return existing_esp(disk) ? 0 : SETUP_ESP_SIZE;
}

static setup_partition_t *plan_add(setup_partition_plan_t *plan, const setup_partition_t *partition) {
    if (plan->count >= SETUP_PARTITION_LIMIT) return NULL;
    plan->partitions[plan->count] = *partition;
    return &plan->partitions[plan->count++];
}

static setup_partition_t new_partition(uint64_t start, uint64_t size, setup_filesystem_t filesystem, setup_mount_t mount) {
    setup_partition_t partition = { .action = SETUP_PARTITION_CREATE, .start = start, .size = size, .filesystem = filesystem, .mount = mount,
                                    .kind = mount == SETUP_MOUNT_EFI ? SETUP_PARTITION_ESP : SETUP_PARTITION_DATA };
    snprintf(partition.label, sizeof(partition.label), "%s", mount == SETUP_MOUNT_EFI ? ESP_LABEL : ROOT_LABEL);
    snprintf(partition.name, sizeof(partition.name), "%s", mount == SETUP_MOUNT_EFI ? "EFI system partition" : mount == SETUP_MOUNT_ROOT ? "OcarinaOs" : "New partition");
    return partition;
}

void setup_plan_existing(setup_answers_t *answers, const setup_disk_t *disk) {
    setup_partition_plan_t *plan = &answers->partition_plan;
    *plan = (setup_partition_plan_t){ 0 };
    for (int index = 0; index < disk->partition_count; index++) plan_add(plan, &disk->partitions[index]);
}

/* Keeps everything, reuses the ESP (or adds one) and puts the ext4 root at the end of the largest free region, the handle at its left. */
void setup_plan_free_space(setup_answers_t *answers, const setup_disk_t *disk) {
    setup_plan_existing(answers, disk);
    setup_partition_plan_t *plan = &answers->partition_plan;
    setup_region_t region = setup_disk_largest_free(disk);
    const setup_partition_t *esp = existing_esp(disk);
    for (int index = 0; index < plan->count; index++)
        if (esp && plan->partitions[index].number == esp->number) plan->partitions[index].mount = SETUP_MOUNT_EFI;
    uint64_t start = region.start, overhead = setup_disk_free_space_overhead(disk);
    if (overhead) {
        setup_partition_t esp = new_partition(start, SETUP_ESP_SIZE, SETUP_FILESYSTEM_FAT32, SETUP_MOUNT_EFI);
        plan_add(plan, &esp);
    }
    uint64_t room = region.size > overhead ? region.size - overhead : 0;
    if (answers->ocarina_size > room || answers->ocarina_size < SETUP_ROOT_MINIMUM) answers->ocarina_size = room;
    setup_partition_t root = new_partition(start + overhead + room - answers->ocarina_size, answers->ocarina_size, SETUP_FILESYSTEM_EXT4, SETUP_MOUNT_ROOT);
    plan_add(plan, &root);
    setup_plan_sort(plan);
}

/* A new GPT: a 512 MiB ESP and the rest for /; the old partitions stay listed as deleted for the Summary. */
void setup_plan_erase(setup_answers_t *answers, const setup_disk_t *disk) {
    setup_partition_plan_t *plan = &answers->partition_plan;
    *plan = (setup_partition_plan_t){ .new_table = 1 };
    for (int index = 0; index < disk->partition_count; index++) {
        setup_partition_t *old = plan_add(plan, &disk->partitions[index]);
        if (old) old->action = SETUP_PARTITION_DELETE;
    }
    uint64_t start = disk->usable_start, end = disk->usable_end;
    answers->ocarina_size = end > start + SETUP_ESP_SIZE ? end - start - SETUP_ESP_SIZE : 0;
    setup_partition_t esp = new_partition(start, SETUP_ESP_SIZE, SETUP_FILESYSTEM_FAT32, SETUP_MOUNT_EFI);
    setup_partition_t root = new_partition(start + SETUP_ESP_SIZE, answers->ocarina_size, SETUP_FILESYSTEM_EXT4, SETUP_MOUNT_ROOT);
    plan_add(plan, &esp);
    plan_add(plan, &root);
}

static int partition_compare(const void *left, const void *right) {
    const setup_partition_t *first = left, *second = right;
    if (first->start != second->start) return first->start < second->start ? -1 : 1;
    return (first->action == SETUP_PARTITION_DELETE) - (second->action == SETUP_PARTITION_DELETE);
}

void setup_plan_sort(setup_partition_plan_t *plan) {
    qsort(plan->partitions, (size_t)plan->count, sizeof(plan->partitions[0]), partition_compare);
}

int setup_plan_free_regions(const setup_partition_plan_t *plan, const setup_disk_t *disk, setup_region_t *regions, int limit) {
    int count = 0;
    uint64_t cursor = disk->usable_start;
    for (int index = 0; index <= plan->count && count < limit; index++) {
        if (index < plan->count && !planned(&plan->partitions[index])) continue;
        uint64_t end = index < plan->count ? plan->partitions[index].start : disk->usable_end;
        if (end > cursor + 1) regions[count++] = (setup_region_t){ cursor, end - cursor };
        if (index < plan->count && plan->partitions[index].start + plan->partitions[index].size > cursor)
            cursor = plan->partitions[index].start + plan->partitions[index].size;
    }
    return count;
}

static int formats(const setup_partition_t *partition) {
    return partition->action == SETUP_PARTITION_CREATE || partition->action == SETUP_PARTITION_FORMAT;
}

static int mount_count(const setup_partition_plan_t *plan, setup_mount_t mount) {
    int count = 0;
    for (int index = 0; index < plan->count; index++) count += planned(&plan->partitions[index]) && plan->partitions[index].mount == mount;
    return count;
}

/* The installer's rules (plan.c) in words a person can act on; the first broken one, or NULL. */
const char *setup_plan_problem(const setup_partition_plan_t *plan, char *text, size_t capacity) {
    const setup_partition_t *root = NULL, *esp = NULL;
    for (int index = 0; index < plan->count; index++) {
        const setup_partition_t *partition = &plan->partitions[index];
        if (!planned(partition)) continue;
        if (partition->mount == SETUP_MOUNT_ROOT) root = partition;
        if (partition->mount == SETUP_MOUNT_EFI) esp = partition;
        if (partition->mount == SETUP_MOUNT_HOME && formats(partition) && partition->filesystem != SETUP_FILESYSTEM_EXT4) {
            snprintf(text, capacity, "Format the partition for /home as ext4.");
            return text;
        }
    }
    int root_fits = root && formats(root) && root->filesystem == SETUP_FILESYSTEM_EXT4 && root->size >= SETUP_ROOT_MINIMUM;
    int esp_fits = esp && esp->filesystem == SETUP_FILESYSTEM_FAT32 && esp->size >= SETUP_FAT32_MINIMUM;
    if (mount_count(plan, SETUP_MOUNT_ROOT) > 1 || mount_count(plan, SETUP_MOUNT_EFI) > 1 || mount_count(plan, SETUP_MOUNT_HOME) > 1)
        snprintf(text, capacity, "Each mount point can be used by one partition only.");
    else if (!root_fits && !esp_fits)
        snprintf(text, capacity, "Create a root partition ( / ) of at least 40 GB, and set the EFI system partition’s mount point to /boot/efi.");
    else if (!root_fits)
        snprintf(text, capacity, "Create or format a root partition ( / ) as ext4, at least 40 GB.");
    else if (!esp_fits)
        snprintf(text, capacity, "Set a FAT32 EFI system partition of at least 300 MB to /boot/efi, or create one.");
    else return NULL;
    return text;
}

static const char *plan_filesystem_word(setup_filesystem_t filesystem) {
    return filesystem == SETUP_FILESYSTEM_FAT32 ? "fat32" : filesystem == SETUP_FILESYSTEM_SWAP ? "swap" : "ext4";
}

static const char *plan_mount_word(setup_mount_t mount) {
    static const char *const words[] = { [SETUP_MOUNT_NONE] = "none", [SETUP_MOUNT_ROOT] = "/", [SETUP_MOUNT_HOME] = "/home", [SETUP_MOUNT_EFI] = "/boot/efi" };
    return words[mount];
}

/* One plan line, or "" for a kept partition that is not mounted (the installer leaves it alone anyway). */
static void plan_line(const setup_partition_plan_t *plan, const setup_partition_t *partition, char *line) {
    line[0] = '\0';
    switch (partition->action) {
    case SETUP_PARTITION_KEEP:
        if (partition->mount != SETUP_MOUNT_NONE) snprintf(line, PLAN_LINE_CAPACITY, "use %d mount=%s", partition->number, plan_mount_word(partition->mount));
        break;
    case SETUP_PARTITION_DELETE:
        if (!plan->new_table) snprintf(line, PLAN_LINE_CAPACITY, "delete %d", partition->number);
        break;
    case SETUP_PARTITION_CREATE:
        snprintf(line, PLAN_LINE_CAPACITY, "create start=%llu size=%llu filesystem=%s mount=%s label=%s", (unsigned long long)partition->start,
                 (unsigned long long)partition->size, plan_filesystem_word(partition->filesystem), plan_mount_word(partition->mount), partition->label);
        break;
    case SETUP_PARTITION_FORMAT:
        snprintf(line, PLAN_LINE_CAPACITY, "format %d filesystem=%s mount=%s label=%s", partition->number, plan_filesystem_word(partition->filesystem),
                 plan_mount_word(partition->mount), partition->label);
        break;
    }
}

static int destroys_data(const setup_answers_t *answers) {
    const setup_partition_plan_t *plan = &answers->partition_plan;
    if (plan->new_table) return 1;
    for (int index = 0; index < plan->count; index++)
        if (plan->partitions[index].action == SETUP_PARTITION_FORMAT || plan->partitions[index].action == SETUP_PARTITION_DELETE) return 1;
    return 0;
}

int setup_plan_write(const setup_answers_t *answers, const char *path) {
    const setup_partition_plan_t *plan = &answers->partition_plan;
    FILE *file = fopen(path, "we");
    if (!file) return -1;
    fprintf(file, "disk=/dev/%s\ntable=%s\nerase=%s\n", answers->disk, plan->new_table ? "new" : "keep", destroys_data(answers) ? "yes" : "no");
    printf("[setup] plan: disk=/dev/%s table=%s\n", answers->disk, plan->new_table ? "new" : "keep");
    for (int index = 0; index < plan->count; index++) {
        char line[PLAN_LINE_CAPACITY];
        plan_line(plan, &plan->partitions[index], line);
        if (!line[0]) continue;
        fprintf(file, "%s\n", line);
        printf("[setup] plan: %s\n", line);
    }
    fflush(stdout);
    return fclose(file) == 0 ? 0 : -1;
}
