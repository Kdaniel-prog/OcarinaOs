#pragma once

/* ── OcarinaOs version metadata ──────────────────────────────────────────
 * Single source of truth – update here only.
 * All subsystems (boot splash, taskbar, kshell, procfs) include this file.
 * ─────────────────────────────────────────────────────────────────────── */

#define OS_NAME          "OcarinaOs"
#define OS_VERSION_MAJOR 0
#define OS_VERSION_MINOR 11
#define OS_VERSION_PATCH 0

/* Human-readable strings */
#define OS_VERSION_STR   "v0.11"
#define OS_ARCH          "x86_64"
#define OS_TAGLINE       "Triple-Personality Hybrid Kernel"

/* Combined display strings */
#define OS_NAME_VER      OS_NAME " " OS_VERSION_STR
#define OS_FULL_BANNER   OS_VERSION_STR "  --  " OS_TAGLINE
