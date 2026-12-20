/* distribution/installer/progress.h — the machine-readable progress stream of ocarina-install --progress <fd> (docs/desktop/installer.md#progress-stream). */
#pragma once
#include <stdint.h>

typedef enum {
    PROGRESS_STEP_DISK,       /* partition table, FAT32 ESP with Limine, ext4 format */
    PROGRESS_STEP_SYSTEM,     /* the live root without /etc and /home */
    PROGRESS_STEP_ACCOUNT,    /* /etc and /home: the account and every setup answer */
    PROGRESS_STEP_FINISH,     /* sync */
} progress_step_t;

#define PROGRESS_DISK_STEPS 4   /* GPT written, ESP formatted, ESP filled, root formatted */

/* Sends the stream to descriptor; without a call nothing is sent. */
void progress_open(int descriptor);
/* One more of the PROGRESS_DISK_STEPS disk steps is done. */
void progress_disk_step_done(void);
/* The bytes the system and account copies will write in total, measured before they start. */
void progress_copy_total(uint64_t bytes);
/* bytes of the copy are written; step is PROGRESS_STEP_SYSTEM or PROGRESS_STEP_ACCOUNT. */
void progress_copied(progress_step_t step, uint64_t bytes);
void progress_finish_started(void);
/* The last line: "installed" after the final sync, or "failed <reason>". */
void progress_installed(void);
void progress_failed(const char *reason);
