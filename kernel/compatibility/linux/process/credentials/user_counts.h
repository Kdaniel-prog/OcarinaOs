#pragma once
#include <stdint.h>
/* Per-user counts behind RLIMIT_NPROC and RLIMIT_SIGPENDING (Linux ucounts); see docs/kernel/linux-abi.md ("Resource limits"). */

/* One more thread of user uid; -ENOMEM only. */
int  user_threads_charge(uint32_t uid);
void user_threads_uncharge(uint32_t uid);
/* The user runs at least count threads. */
int  user_threads_at_least(uint32_t uid, uint64_t count);
/* One more queued signal of user uid; -EAGAIN at the limit unless override (kernel-sent signals). */
int  user_signals_charge(uint32_t uid, uint64_t limit, int override);
void user_signals_uncharge(uint32_t uid);
