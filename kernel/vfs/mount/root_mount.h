#pragma once
/* root=PARTUUID=<guid> on the kernel command line: that partition becomes "/" (see docs/desktop/installer.md). */

/* Mounts the root partition over the boot ramfs and moves /sys, /dev, /proc, /run, /tmp and /mnt onto it; no-op without root=. */
void root_filesystem_mount(void);
