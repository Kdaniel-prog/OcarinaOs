#pragma once
#include "vfs/vfs.h"
#include <stdint.h>

/* Mount devfs at /dev and register all devices.
   Must be called after vfs_init() and ramfs_init(). */
void devfs_init(vnode_t *dev_dir);

/* ── Input event push API (Phase M1b/M1c) ───────────────────────── *
 * Called from the PS/2 keyboard and mouse IRQ handlers to feed
 * evdev-style events into /dev/input/event0 and event1.
 * type: EV_SYN=0, EV_KEY=1, EV_REL=2
 * code: key scancode or REL_X/REL_Y axis
 * value: 1=press, 0=release, or relative delta
 * ──────────────────────────────────────────────────────────────── */
void devfs_kbd_push  (uint16_t type, uint16_t code, int32_t value);
void devfs_mouse_push(uint16_t type, uint16_t code, int32_t value);

/* ── Shared memory API (Phase M3) ───────────────────────────────── *
 * Allocates contiguous physical pages and creates a vnode at
 * /dev/shm/<name>.  Both compositor and clients open+mmap the node
 * (MAP_SHARED) to obtain a shared pixel buffer.
 * Returns the vnode on success, NULL on failure.
 * ──────────────────────────────────────────────────────────────── */
vnode_t *devfs_shm_create(const char *name, uint64_t size);
