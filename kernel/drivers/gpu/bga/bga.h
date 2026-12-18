/*
 * kernel/drivers/gpu/bga/bga.h — Bochs Display Adapter (BGA / VBE Dispi) driver
 *
 * The BGA VBE extension is built into every QEMU -vga std device and
 * VirtualBox.  It lets the kernel set any arbitrary resolution and bit
 * depth at run-time, without touching the VGA register file.
 *
 * USAGE (in kmain, after VMM is up, before gfx code runs):
 *
 *   void *fb_base = limine_fb->address;
 *   int   fb_w    = (int)limine_fb->width;
 *   int   fb_h    = (int)limine_fb->height;
 *
 *   if (bga_try_set_mode(1280, 720)) {
 *       fb_w = 1280; fb_h = 720;   // BGA changed the mode; address unchanged
 *   }
 *   fb_init(fb_base, fb_w, fb_h, fb_w * 4, 32);
 *
 * The physical framebuffer address (BAR0 of PCI 1234:1111) stays the
 * same after a mode change — only width, height, and pitch change.
 */
#pragma once
#include <stdint.h>

/*
 * bga_try_set_mode — switch BGA to w×h at 32 bpp in linear-frame-buffer mode.
 *
 * Returns 1 if BGA is present and the mode was applied.
 * Returns 0 if the BGA VBE extension is not found (fall back to Limine mode).
 */
int bga_try_set_mode(int w, int h);
/* S3: keeps the Dispi mode registers (the firmware's resume sets a VGA text mode) and sets them again on wake. */
void bga_suspend(void);
void bga_resume(void);
