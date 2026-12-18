/* kernel/mm/reclaim/pressure.h — memory pressure stall information, /proc/pressure/memory (see docs/kernel/memory.md, "Pressure"). */
#pragma once
#include <stdint.h>
#include "lib/text/text.h"

/* A thread waits for memory (direct reclaim, an OOM victim's exit, swap-in) between these two calls. */
void pressure_stall_begin(void);
void pressure_stall_end(void);

/* The /proc/pressure/memory text: "some avg10=… avg60=… avg300=… total=…" and the same for "full". */
uint64_t pressure_format(text_t *text);

typedef struct pressure_trigger pressure_trigger_t;
/* Parses "some|full <threshold us> <window us>" (Linux rules: window 500 ms to 10 s); NULL and *error when invalid. */
pressure_trigger_t *pressure_trigger_create(const char *text, uint64_t length, int *error);
void                pressure_trigger_destroy(pressure_trigger_t *trigger);
/* 1 once since the stall grew by the threshold within one window (Linux takes the event in poll). */
int                 pressure_trigger_take_event(pressure_trigger_t *trigger);
/* Called after a stall that fired a trigger (any context: it must only defer work). */
void                pressure_set_trigger_notify(void (*notify)(void));
