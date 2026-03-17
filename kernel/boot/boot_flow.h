#pragma once

/* Boot splash — call these from kmain as each subsystem initialises. */

/* Draw the static splash frame (logo, bar outline).
 * Call after fb_init(), before any other boot_splash_* calls. */
void boot_splash_init(void);

/* Instantly advance the progress bar to pct (0-100) with a step label.
 * Safe to call from the main kernel thread (no sched_yield). */
void boot_splash_step(int pct, const char *label);

/* Called as a kernel thread entry point: runs the BIOS countdown (5 s),
 * then invokes the post-splash callback (compositor + wizard launch). */
void boot_flow_run(void);

/* Register a callback invoked once at the END of the splash (after countdown).
 * Use this to launch compositor + setup wizard so they start after the splash. */
void boot_flow_set_post_splash(void (*cb)(void));

/* Exported so the sidebar can reuse the logo renderer. */
void boot_logo_draw_small(int cx, int cy, int tgt_w, int tgt_h);

/*
 * boot_logo_draw_small — render the ocarina logo at any target size.
 * (cx, cy) is the center point on the framebuffer.
 * tgt_w × tgt_h is the output rectangle size.
 * Box-filtered; alpha from inverse-whiteness; composites over existing pixels.
 */
void boot_logo_draw_small(int cx, int cy, int tgt_w, int tgt_h);
