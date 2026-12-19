/* distribution/installer/target.h — formatting the planned partitions and filling the new system: root tree, ESP, fstab (docs/desktop/installer.md). */
#pragma once
#include "gpt_table.h"
#include "plan.h"

/* Formats every created and formatted partition with its file system and label. */
int target_format(const plan_t *plan, const gpt_table_t *table);
/* Mounts the ESP, copies Limine and the kernel and writes the boot menu (other systems on the ESP included). */
int target_esp_fill(const plan_t *plan, const gpt_table_t *table);
/* Mounts / (and /home), copies the running system into it and writes /etc/fstab; counts the files copied. */
int target_root_fill(const plan_t *plan, const gpt_table_t *table, uint32_t *files_copied);
