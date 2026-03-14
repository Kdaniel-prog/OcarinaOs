#pragma once

/* Boot splash → desktop launcher.  Called as a kernel thread entry point. */
void boot_flow_run(void);

/*
 * boot_logo_draw_small — render the ocarina logo at any target size.
 * (cx, cy) is the center point on the framebuffer.
 * tgt_w × tgt_h is the output rectangle size.
 * Box-filtered; alpha from inverse-whiteness; composites over existing pixels.
 */
void boot_logo_draw_small(int cx, int cy, int tgt_w, int tgt_h);
