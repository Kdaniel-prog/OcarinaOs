/* kernel/core/boot_parameters.h — kernel command line of the Limine boot entry (see docs/boot.md). */
#pragma once
#include <stdint.h>

typedef struct {
    int         console_log_level;       /* loglevel=N: console prints levels below N; 0 = not given */
    const char *init_path;               /* init=PATH: the only user program started, NULL = the default set */
    int         smp_disabled;            /* nosmp: application processors stay halted */
    int         mode_setting_disabled;   /* nomodeset: no GPU driver, the firmware framebuffer stays */
    int         linux_drivers_disabled;  /* noshim: the Linux driver compatibility layer does not start */
    int64_t     panic_reboot_seconds;    /* panic=N: reboot N s after a panic, at once if negative, 0 = halt */
    int         recovery;                /* recovery: a busybox shell on the console instead of the desktop */
    const char *self_test;               /* ocarina.self_test=NAME: a test boot that injects faults (docs/testing.md) */
} boot_parameters_t;

/* Copies and parses the command line; call once early in kmain, before anything reads boot_parameters. */
void boot_parameters_parse(void);
extern boot_parameters_t boot_parameters;
/* 1 if the command line asked for the named self-test, such as "stack" or "faults". */
int boot_parameters_self_test(const char *name);
