/* kernel/drivers/gpu/self_test/gpu_self_test.h — GPU test boot (ocarina.self_test=gpu): one GPU-TEST line per check (see docs/drivers/gpu-testing.md). */
#pragma once
#include <stdint.h>
#include "hal/bus/pci.h"
#include "lib/text/text.h"

#define GPU_TEST_DETAIL_CAPACITY 160

typedef enum { GPU_TEST_PASS, GPU_TEST_FAIL, GPU_TEST_SKIP } gpu_test_status_t;

typedef struct {
    const char         *profile;   /* amd, nvidia, intel, virtio, qemu-vga, synthetic, other */
    const pci_device_t *device;
} gpu_test_subject_t;

/* Prints "GPU-TEST <PASS|FAIL|SKIP> <profile> <bus:device.function> <check>: <detail>" as one serial write. */
void gpu_test_report(const gpu_test_subject_t *subject, const char *check, gpu_test_status_t status, const char *detail);
void gpu_test_append_size(text_t *text, uint64_t bytes);
/* Starts the test thread when the command line has ocarina.self_test=gpu. */
void gpu_self_test_start(void);
/* QEMU's edu and ivshmem devices: interrupts, DMA, command completion, error paths, a large device-memory BAR. */
void gpu_synthetic_test_run(void);
