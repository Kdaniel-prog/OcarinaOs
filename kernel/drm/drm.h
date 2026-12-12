/* kernel/drm/drm.h — DRM device nodes /dev/dri/card0 and /dev/dri/renderD128 (see docs/drivers/graphics.md). */
#pragma once
#include "vfs/vfs.h"

/* Creates the nodes under /dev/dri when a supported GPU is active. */
void drm_create_device_nodes(vnode_t *dri_directory);
