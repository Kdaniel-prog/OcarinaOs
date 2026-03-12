#pragma once

/* Interactive kernel shell – runs as a PERSONALITY_KERNEL thread.
 * Call kshell_run() as the thread entry; it never returns. */
void kshell_run(void);
