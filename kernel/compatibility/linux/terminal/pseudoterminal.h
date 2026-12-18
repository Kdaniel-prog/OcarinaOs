#pragma once
/* /dev/ptmx, /dev/pts and /dev/tty; see docs/kernel/linux-abi.md ("Terminals"). */

struct vnode;

void pseudoterminal_initialize(struct vnode *device_directory);
