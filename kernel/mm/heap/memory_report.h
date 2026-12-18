/* kernel/mm/heap/memory_report.h — memory counters as /proc text and serial log lines (see docs/kernel/memory.md). */
#pragma once
#include <stdint.h>

/* Each writer fills buffer with the whole file and returns its length (truncated to capacity). */
uint64_t memory_report_meminfo(char *buffer, uint64_t capacity);
uint64_t memory_report_tags(char *buffer, uint64_t capacity);
/* One "[MEM]" line per subsystem tag that holds memory. */
void     memory_report_log(void);
