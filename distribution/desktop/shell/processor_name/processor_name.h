/* distribution/desktop/shell/processor_name/processor_name.h — the processor's marketing name from CPUID (docs/desktop/shell.md#shared-modules). */
#pragma once

/* "AMD Ryzen 5 5600X 6-Core Processor", or "" when the processor has no brand string. */
void processor_name_read(char *name, int capacity);
