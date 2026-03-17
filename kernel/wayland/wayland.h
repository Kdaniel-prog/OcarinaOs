/*
 * kernel/wayland/wayland.h — In-kernel Wayland compositor server
 *
 * Implements the core Wayland wire protocol so that Chromium/Brave's
 * Ozone-Wayland backend can connect and render.
 *
 * Socket path: /tmp/wayland-0   (set XDG_RUNTIME_DIR=/tmp in Brave env)
 *
 * Globals advertised:
 *   name=1  wl_compositor    v4
 *   name=2  wl_shm           v1
 *   name=3  xdg_wm_base      v2
 *   name=4  wl_output        v3
 *   name=5  wl_seat          v5
 */
#pragma once
#include <stdint.h>

/* Called once during kernel init (after VFS is up). */
void wayland_init(void);

/* Called every kernel tick / scheduler idle to service clients. */
void wayland_tick(void);
