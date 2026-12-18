/* kernel/core/boot_parameters.h — kernel command line of the Limine boot entry (see docs/kernel/boot.md). */
#pragma once
#include <stdint.h>

typedef struct {
    const char *init_path;               /* init=PATH: the only user program started, NULL = the default set */
    int         smp_disabled;            /* nosmp: application processors stay halted */
    int         mode_setting_disabled;   /* nomodeset: no GPU driver, the firmware framebuffer stays */
    int         linux_drivers_disabled;  /* noshim: the Linux driver compatibility layer does not start */
    int         linux_graphics;          /* ocarina.drm=linux: Linux's DRM and GPU drivers own the GPU (docs/drivers/graphics.md) */
    int64_t     panic_reboot_seconds;    /* panic=N: reboot N s after a panic, at once if negative, 0 = halt */
    int         recovery;                /* recovery: a busybox shell on the console instead of the desktop */
} boot_parameters_t;

/* Copies and parses the command line; call once early in kmain, before anything reads boot_parameters. */
void boot_parameters_parse(void);
extern boot_parameters_t boot_parameters;
/* 1 when the command line has the word key=value. */
int boot_parameters_has(const char *key, const char *value);
/* Integer value of key=...: decimal or 0x hexadecimal, optional '-'; default_value when key is absent or malformed. */
int64_t boot_parameters_integer(const char *key, int64_t default_value);
/* 1 if the command line asked for the named self-test (ocarina.self_test=NAME), such as "stack" or "faults" (docs/testing.md). */
int boot_parameters_self_test(const char *name);
const char *boot_parameters_text(void);
int boot_parameters_string(const char *key, char *buffer, uint64_t capacity);
