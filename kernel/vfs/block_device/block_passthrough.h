/* kernel/vfs/block_device/block_passthrough.h — device command ioctls of disk nodes: SG_IO, HDIO_DRIVE_CMD, NVME_IOCTL_ID and NVME_IOCTL_ADMIN_CMD (see docs/drivers/storage.md, "Disk health"). */
#pragma once
#include "block/block.h"

/* Runs on the whole disk of a partition; -ENOTTY for any other request or a disk without the matching pass-through. */
int64_t block_passthrough_ioctl(block_device_t *device, uint64_t request, uint64_t argument);
