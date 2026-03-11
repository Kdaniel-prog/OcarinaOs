#pragma once
#include "caps.h"

struct process;

// Draw a permission popup on the framebuffer, wait for keyboard Y/N.
// If granted, calls cap_grant(proc, cap) and returns 1.
// If denied, returns 0. proc may be NULL (no grant is stored).
int  perm_request(struct process *proc, cap_t cap, const char *app_name);

void perm_init(void);
