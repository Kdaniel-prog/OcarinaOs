#pragma once
#include <stdint.h>

// ── Process capability bitmask ────────────────────────────────────────────────
typedef uint64_t cap_t;

#define CAP_NONE     0ULL
#define CAP_NET      (1ULL << 0)    // outbound network connections
#define CAP_CAM      (1ULL << 1)    // camera device
#define CAP_MIC      (1ULL << 2)    // microphone / audio input
#define CAP_FS_WRITE (1ULL << 3)    // write to any filesystem path
#define CAP_FS_READ  (1ULL << 4)    // read from any filesystem path
#define CAP_DISPLAY  (1ULL << 5)    // direct framebuffer / GPU access
#define CAP_PROC     (1ULL << 6)    // inspect / signal other processes
#define CAP_DRIVER   (1ULL << 7)    // load kernel-mode drivers
#define CAP_AUDIO    (1ULL << 8)    // audio output (speaker)
#define CAP_LOCATION (1ULL << 9)    // GPS / location services

// Returns the human-readable name for a single capability bit.
const char *cap_name(cap_t cap);

// Forward-declare process_t so callers only need caps.h.
struct process;

int  cap_check (struct process *proc, cap_t cap); // 1 = has cap
void cap_grant (struct process *proc, cap_t cap);
void cap_revoke(struct process *proc, cap_t cap);
