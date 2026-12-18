/* kernel/mm/reclaim/swap/zram.h — compressed swap in RAM (see docs/kernel/memory.md, "Swap"). */
#pragma once

/* Adds /dev/zram0: half of RAM, LZ4, priority 100, like systemd's zram-generator default. */
void zram_initialize(void);
