#pragma once
/* Mounts every block device that holds a known filesystem at /mnt/<device name>; see docs/filesystems.md. */
void disk_mount_all(void);
