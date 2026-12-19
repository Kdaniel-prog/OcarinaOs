/* distribution/installer/plan_install.c — carries out a partition plan: safety checks, partition table, formats, ESP and root (docs/desktop/installer.md). */
#include "plan_install.h"
#include "block_file.h"
#include "gpt.h"
#include "plan_table.h"
#include "progress.h"
#include "system.h"
#include "target.h"
#include "volumes.h"

#define REFUSAL_TEXT "the disk holds data, pass --erase to replace it"

static gpt_table_t table;

/* Data is lost only with --erase or erase=yes; the disk's mounted volumes are unmounted, as BLKRRPART refuses them; nothing is written yet. */
static int disk_prepare(const block_file_t *disk, const plan_t *plan) {
    int mounted = volumes_mounted(plan->disk);
    if (mounted < 0) { log_failure("cannot read /proc/mounts"); return -1; }
    int holds_data = mounted || gpt_disk_in_use(disk);
    if (((plan->new_table && holds_data) || plan_destroys_data(plan)) && !plan->erase) { log_failure(REFUSAL_TEXT); return -1; }
    if (volumes_unmount(plan->disk) < 0) { log_failure("a volume of the disk is in use"); return -1; }
    if (block_file_reread_partitions(disk) < 0) { log_failure("a partition of the disk is in use"); return -1; }
    return 0;
}

static void table_log(const plan_t *plan) {
    log_line_t line;
    log_line_begin(&line, "[installer] GPT written on ");
    log_line_add(&line, plan->disk);
    log_line_add(&line, plan->new_table ? ": new table, root PARTUUID=" : ": table edited, root PARTUUID=");
    log_line_add_guid(&line, gpt_entry_unique_guid(&table.entries[plan_find_mount(plan, PLAN_MOUNT_ROOT)->number - 1]));
    log_line_emit(&line);
}

static int disk_partition(const block_file_t *disk, plan_t *plan) {
    if (disk_prepare(disk, plan) < 0) return -1;
    if (plan->new_table ? gpt_create(disk, &table) < 0 : gpt_table_read(disk, &table) < 0) {
        log_failure(plan->new_table ? "writing the GPT" : "the disk has no GPT that can be edited, use table=new");
        return -1;
    }
    if (plan_table_apply(plan, &table) < 0) return -1;
    if (gpt_table_write(&table) < 0) { log_failure("writing the GPT"); return -1; }
    if (block_file_reread_partitions(disk) < 0) { log_failure("the kernel did not accept the new partition table"); return -1; }
    table_log(plan);
    progress_disk_step_done();
    return 0;
}

static void installed_log(const plan_t *plan, uint32_t files_copied) {
    log_line_t line;
    log_line_begin(&line, "[installer] root ready: ext4 with ");
    log_line_add_decimal(&line, files_copied);
    log_line_add(&line, " files copied");
    log_line_emit(&line);
    log_line_begin(&line, "[installer] installed: boot with root=PARTUUID=");
    log_line_add_guid(&line, gpt_entry_unique_guid(&table.entries[plan_find_mount(plan, PLAN_MOUNT_ROOT)->number - 1]));
    log_line_emit(&line);
}

int plan_install(plan_t *plan) {
    block_file_t disk;
    if (block_file_open(&disk, plan->disk) < 0) { log_failure("cannot open the disk"); return -1; }
    int result = disk_partition(&disk, plan);
    if (result == 0) result = target_format(plan, &table);
    if (result == 0) progress_disk_step_done();
    if (result == 0) result = target_esp_fill(plan, &table);
    if (result == 0) progress_disk_step_done();
    uint32_t files_copied = 0;
    if (result == 0) result = target_root_fill(plan, &table, &files_copied);
    block_file_close(&disk);
    if (result < 0) return -1;
    progress_finish_started();
    system_sync();
    installed_log(plan, files_copied);
    return 0;
}
