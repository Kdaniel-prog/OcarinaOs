/* kernel/core/kexec/kexec.h — load a new kernel image and jump into it without firmware, Linux kexec_load (see docs/kernel/crash-capture.md). */
#pragma once
#include <stdint.h>

#define KEXEC_SEGMENT_MAX 16

/* struct kexec_segment from linux/kexec.h, same layout. */
typedef struct {
    uint64_t buffer;        /* user address of the data */
    uint64_t buffer_size;
    uint64_t memory;        /* physical destination, page aligned */
    uint64_t memory_size;   /* page aligned; the part after buffer_size is zeroed */
} kexec_segment_t;

/* Linux do_kexec_load: checks and copies the segments as the image to boot (none: unload); 0 or a negative errno. */
int  kexec_image_load(uint64_t entry, const kexec_segment_t *segments, uint64_t segment_count);
/* Before reboot(LINUX_REBOOT_CMD_KEXEC): -EBUSY during a load, -EINVAL with no image, 0 once the image can no longer change. */
int  kexec_reboot_claim(void);
/* After kexec_reboot_claim: stops CPUs and DMA, copies the image into place and enters it. */
void __attribute__((noreturn)) kexec_reboot(void);
