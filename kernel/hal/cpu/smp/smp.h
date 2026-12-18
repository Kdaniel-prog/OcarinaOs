/* kernel/hal/cpu/smp/smp.h — application processor startup through the Limine MP request (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>
#include "hal/cpu/suspend/cpu_state.h"

#define SMP_MAXIMUM_CPUS 64

/* Start every application processor; each one does the per-CPU setup and then runs idle (the scheduler's idle loop). */
void smp_initialize(void (*idle)(void));

/* sched_cpu_offline's last step on the leaving CPU, interrupts off: out of the online mask, waiters woken, then hlt for good. */
void __attribute__((noreturn)) smp_offline_current_cpu(void);
/* Thread context: 1 once cpu has left the online mask, 0 when deadline_tick (0 = never) came first. */
int  smp_wait_for_cpu_offline(uint32_t cpu, uint64_t deadline_tick);
/* Thread context: restarts an offline AP through the trampoline with control_state; 0, or -EIO after a second. */
int  smp_cpu_online(uint32_t cpu, const cpu_control_state_t *control_state);

/* Panic and kexec: halt every other online CPU through an NMI and wait (bounded) until each has stopped. */
void smp_stop_other_cpus(void);
/* 1 while a stop is under way: the NMI handler then parks its CPU with smp_stopped_cpu_halt. */
int  smp_stop_requested(void);
void __attribute__((noreturn)) smp_stopped_cpu_halt(void);
