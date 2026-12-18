/* kernel/core/panic/stack_protector.h — -fstack-protector-strong canary and the stack self-test (see docs/kernel/kernel-hardening.md). */
#pragma once

/* Seeds the canary from the random generator; kmain calls it once, before any other thread exists. */
void stack_protector_initialize(void);
/* With the kernel command line "ocarina.self_test=stack": smashes a canary, then overflows a kernel stack (halts). */
void stack_self_test_start(void);
