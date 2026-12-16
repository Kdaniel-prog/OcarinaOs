/* kernel/drm/drm.h — DRM device nodes /dev/dri/card0 and /dev/dri/renderD128 (see docs/drivers/graphics.md). */
#pragma once
#include "vfs/vfs.h"

/* Probes the GPU drivers; when one finds its device, creates card0 and, for render drivers, renderD128. */
void drm_create_device_nodes(vnode_t *dev_directory);
