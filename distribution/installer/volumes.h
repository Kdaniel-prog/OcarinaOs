/* distribution/installer/volumes.h — the mounted volumes of the target disk, read from /proc/mounts (docs/desktop/installer.md). */
#pragma once

/* Calls visit with the mount point of every volume of disk (the disk node or one of its partitions); the count visited, or -1 on the first failure. */
typedef int (*volume_visit_t)(const char *mount_point);
int volumes_visit(const char *disk, volume_visit_t visit);
/* How many volumes of disk (the whole disk or its partitions) are mounted; -1 when /proc/mounts is unreadable. */
int volumes_mounted(const char *disk);
/* umount(2) of every volume of disk, so the partition table can be replaced; -1 when one is still in use. */
int volumes_unmount(const char *disk);
