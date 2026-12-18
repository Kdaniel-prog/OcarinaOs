/* kernel/drivers/storage/nvme/nvme.h — NVMe controller driver. */
#pragma once

/* Resets every NVMe controller, creates one I/O queue pair and registers each namespace as a block device. */
void nvme_initialize(void);
