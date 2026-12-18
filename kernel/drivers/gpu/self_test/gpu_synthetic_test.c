/* kernel/drivers/gpu/self_test/gpu_synthetic_test.c — QEMU edu and ivshmem devices stand in for the GPU paths QEMU cannot emulate (see docs/drivers/gpu-testing.md). */
#include "gpu_self_test.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "mm/physical/dma.h"
#include "mm/virtual/vmm.h"
#include "sched/sched.h"
#include "lib/memory.h"
#include <stddef.h>

/* QEMU docs/specs/edu.rst */
#define EDU_VENDOR                   0x1234
#define EDU_DEVICE                   0x11E8
#define EDU_IDENTIFICATION           0x00
#define EDU_IDENTIFICATION_VALUE     0x010000EDu   /* version 1.0 */
#define EDU_LIVENESS                 0x04          /* reads back the bitwise inverse of the last write */
#define EDU_FACTORIAL                0x08
#define EDU_STATUS                   0x20
#define EDU_INTERRUPT_STATUS         0x24
#define EDU_INTERRUPT_RAISE          0x60
#define EDU_INTERRUPT_ACKNOWLEDGE    0x64
#define EDU_DMA_SOURCE               0x80
#define EDU_DMA_DESTINATION          0x88
#define EDU_DMA_COUNT                0x90
#define EDU_DMA_COMMAND              0x98
#define EDU_STATUS_INTERRUPT_ON_FACTORIAL 0x80
#define EDU_INTERRUPT_FACTORIAL      0x001
#define EDU_INTERRUPT_DMA            0x100
#define EDU_INTERRUPT_TEST           0x1000
#define EDU_DMA_RUN                  0x1
#define EDU_DMA_TO_MEMORY            0x2
#define EDU_DMA_INTERRUPT            0x4
#define EDU_DMA_WINDOW               0x40000
#define EDU_DMA_WINDOW_SIZE          4096
#define EDU_REGISTER_WINDOW          4096
#define EDU_LIVENESS_PATTERN         0x12345678u
#define EDU_FACTORIAL_INPUT          10
#define EDU_FACTORIAL_RESULT         3628800u
#define EDU_INTERRUPT_TIMEOUT_MS     2000    /* DMA completes after 100 ms of virtual time; a loaded host needs slack */
#define EDU_LOST_INTERRUPT_MS        50
#define DMA_TEST_PATTERN_MULTIPLIER  0x9E3779B97F4A7C15ULL
#define DMA_UNTOUCHED_BYTE           0xA5

#define IVSHMEM_VENDOR               0x1AF4
#define IVSHMEM_DEVICE               0x1110
#define IVSHMEM_MEMORY_BAR           2
#define IVSHMEM_MINIMUM_SIZE         (256ULL << 20)
#define PAGE_SIZE_BYTES              4096
#define VRAM_TEST_PATTERN            0x0CA21A0000C0FFEEULL

typedef struct {
    gpu_test_subject_t  subject;
    volatile uint8_t   *registers;
    wait_queue_t        wait_queue;
    volatile uint32_t   received;   /* interrupt status bits seen and acknowledged */
    uint32_t            awaited;
} edu_t;

static uint32_t edu_read(const edu_t *edu, uint32_t offset) { return *(volatile uint32_t *)(edu->registers + offset); }
static void edu_write(edu_t *edu, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(edu->registers + offset) = value; }
static void edu_write64(edu_t *edu, uint32_t offset, uint64_t value) { *(volatile uint64_t *)(edu->registers + offset) = value; }

static void edu_interrupt(void *context) {
    edu_t *edu = context;
    uint32_t status = edu_read(edu, EDU_INTERRUPT_STATUS);
    if (!status) return;   // a shared INTx line raised by another device
    edu_write(edu, EDU_INTERRUPT_ACKNOWLEDGE, status);
    __atomic_or_fetch(&edu->received, status, __ATOMIC_RELEASE);
    wait_queue_wake_all(&edu->wait_queue);
}

static int edu_interrupt_arrived(void *context) {
    edu_t *edu = context;
    return (__atomic_load_n(&edu->received, __ATOMIC_ACQUIRE) & edu->awaited) != 0;
}

/* Blocks until one of bits arrives or the timeout passes; consumes the bits. */
static int edu_wait(edu_t *edu, uint32_t bits, uint64_t milliseconds) {
    edu->awaited = bits;
    uint64_t deadline = tick_count + milliseconds * 1000000 / SYSTEM_TIMER_NANOSECONDS_PER_TICK + 1;
    int arrived = wait_queue_wait_timeout(&edu->wait_queue, edu_interrupt_arrived, edu, deadline);
    __atomic_and_fetch(&edu->received, ~bits, __ATOMIC_RELEASE);
    return arrived;
}

static void report(const edu_t *edu, const char *check, int passed, const char *detail) {
    gpu_test_report(&edu->subject, check, passed ? GPU_TEST_PASS : GPU_TEST_FAIL, detail);
}

static void edu_test_registers(edu_t *edu) {
    report(edu, "identify", edu_read(edu, EDU_IDENTIFICATION) == EDU_IDENTIFICATION_VALUE, "edu identification register reads version 1.0");
    edu_write(edu, EDU_LIVENESS, EDU_LIVENESS_PATTERN);
    report(edu, "mmio", edu_read(edu, EDU_LIVENESS) == ~EDU_LIVENESS_PATTERN, "liveness register returns the inverse of the written value");
}

static void edu_test_interrupt(edu_t *edu, pci_interrupt_mode_t mode) {
    edu_write(edu, EDU_INTERRUPT_RAISE, EDU_INTERRUPT_TEST);
    int arrived = edu_wait(edu, EDU_INTERRUPT_TEST, EDU_INTERRUPT_TIMEOUT_MS);
    report(edu, "interrupts", arrived && mode == PCI_INTERRUPT_MSI,
           !arrived ? "raised interrupt never arrived" : mode == PCI_INTERRUPT_MSI ? "MSI delivered, handler acknowledged it" : "interrupt arrived, but not through MSI");
}

static void edu_test_command(edu_t *edu) {
    edu_write(edu, EDU_STATUS, EDU_STATUS_INTERRUPT_ON_FACTORIAL);
    edu_write(edu, EDU_FACTORIAL, EDU_FACTORIAL_INPUT);
    int arrived = edu_wait(edu, EDU_INTERRUPT_FACTORIAL, EDU_INTERRUPT_TIMEOUT_MS);
    report(edu, "command-submission", arrived && edu_read(edu, EDU_FACTORIAL) == EDU_FACTORIAL_RESULT,
           arrived ? "factorial command completed by interrupt with the right result" : "factorial command never completed");
}

/* One transfer between RAM and the device's 4 KiB buffer, completed by interrupt. */
static int edu_dma(edu_t *edu, uint64_t source, uint64_t destination, uint32_t direction) {
    edu_write64(edu, EDU_DMA_SOURCE, source);
    edu_write64(edu, EDU_DMA_DESTINATION, destination);
    edu_write64(edu, EDU_DMA_COUNT, EDU_DMA_WINDOW_SIZE);
    dma_memory_barrier();
    edu_write64(edu, EDU_DMA_COMMAND, EDU_DMA_RUN | EDU_DMA_INTERRUPT | direction);
    return edu_wait(edu, EDU_INTERRUPT_DMA, EDU_INTERRUPT_TIMEOUT_MS);
}

static int pattern_matches(const dma_buffer_t *buffer, int fill) {
    uint64_t *words = buffer->virtual_address;
    for (uint32_t index = 0; index < EDU_DMA_WINDOW_SIZE / sizeof(uint64_t); index++) {
        uint64_t expected = (index + 1) * DMA_TEST_PATTERN_MULTIPLIER;
        if (fill) words[index] = expected;
        else if (words[index] != expected) return 0;
    }
    return 1;
}

static int bytes_all(const dma_buffer_t *buffer, uint8_t value) {
    const uint8_t *bytes = buffer->virtual_address;
    for (uint32_t index = 0; index < EDU_DMA_WINDOW_SIZE; index++) if (bytes[index] != value) return 0;
    return 1;
}

static void edu_test_dma(edu_t *edu, const dma_buffer_t *buffer) {
    pattern_matches(buffer, 1);
    int sent = edu_dma(edu, buffer->physical_address, EDU_DMA_WINDOW, 0);
    memset(buffer->virtual_address, 0, EDU_DMA_WINDOW_SIZE);
    int returned = sent && edu_dma(edu, EDU_DMA_WINDOW, buffer->physical_address, EDU_DMA_TO_MEMORY);
    report(edu, "dma", returned && pattern_matches(buffer, 0),
           returned ? "4 KiB pattern sent to the device and read back by DMA, each transfer completed by interrupt" : "a DMA transfer never completed");
}

/* Bad requests must fail cleanly: an out-of-range DMA, a lost interrupt and a reset the function cannot do. */
static void edu_test_errors(edu_t *edu, const dma_buffer_t *buffer) {
    memset(buffer->virtual_address, DMA_UNTOUCHED_BYTE, EDU_DMA_WINDOW_SIZE);
    int completed = edu_dma(edu, EDU_DMA_WINDOW + EDU_DMA_WINDOW_SIZE, buffer->physical_address, EDU_DMA_TO_MEMORY);
    int refused = completed && bytes_all(buffer, DMA_UNTOUCHED_BYTE);
    int timed_out = !edu_wait(edu, EDU_INTERRUPT_TEST, EDU_LOST_INTERRUPT_MS);
    int reset_refused = !pci_function_reset(edu->subject.device);
    report(edu, "error-handling", refused && timed_out && reset_refused,
           !refused ? "out-of-range DMA was not refused" : !timed_out ? "a missing interrupt was not detected"
           : !reset_refused ? "FLR reported success on a function without FLR"
           : "out-of-range DMA refused with memory untouched, lost interrupt detected by timeout, FLR refused without the capability");
}

static void edu_test_with_interrupt(edu_t *edu) {
    pci_interrupt_mode_t mode = pci_attach_interrupt(edu->subject.device, edu_interrupt, edu);
    if (mode == PCI_INTERRUPT_NONE) { report(edu, "interrupts", 0, "no interrupt could be attached"); return; }
    edu_test_interrupt(edu, mode);
    edu_test_command(edu);
    dma_buffer_t buffer;
    if (dma_allocate(1, DMA_LIMIT_32_BIT, &buffer)   /* the suite starts edu with dma_mask=0xffffffff */) {
        edu_test_dma(edu, &buffer);
        edu_test_errors(edu, &buffer);
        dma_free(buffer.physical_address, 1);
    } else {
        report(edu, "dma", 0, "no DMA page below 4 GiB");
    }
    pci_detach_interrupt(edu->subject.device, edu_interrupt, edu);
}

static void edu_test(const pci_device_t *device) {
    edu_t edu = { .subject = { "synthetic", device }, .wait_queue = WAIT_QUEUE_INITIALIZER };
    pci_bar_t bar;
    if (!pci_read_bar(device, 0, &bar) || bar.is_io_space) { report(&edu, "bars", 0, "edu BAR0 missing"); return; }
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    edu.registers = vmm_map_mmio(bar.address, EDU_REGISTER_WINDOW);
    if (!edu.registers) { report(&edu, "mmio", 0, "ioremap of BAR0 failed"); return; }
    edu_test_registers(&edu);
    edu_test_with_interrupt(&edu);
    pci_disable_bus_mastering(device);
    vmm_unmap_mmio(edu.registers);
}

static int page_round_trip(volatile uint64_t *page) {
    page[0] = VRAM_TEST_PATTERN;
    page[PAGE_SIZE_BYTES / sizeof(uint64_t) - 1] = ~VRAM_TEST_PATTERN;
    dma_memory_barrier();
    return page[0] == VRAM_TEST_PATTERN && page[PAGE_SIZE_BYTES / sizeof(uint64_t) - 1] == ~VRAM_TEST_PATTERN;
}

/* A large 64-bit prefetchable BAR behaves like a VRAM aperture: write-combining map, first and last page round trip. */
static void ivshmem_test(const pci_device_t *device) {
    gpu_test_subject_t subject = { "synthetic", device };
    pci_bar_t bar;
    if (!pci_read_bar(device, IVSHMEM_MEMORY_BAR, &bar) || !bar.is_64_bit || !bar.is_prefetchable || bar.size < IVSHMEM_MINIMUM_SIZE) {
        gpu_test_report(&subject, "vram", GPU_TEST_FAIL, "ivshmem BAR2 is not a 64-bit prefetchable BAR of 256 MiB or more");
        return;
    }
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE);
    volatile uint8_t *memory = vmm_map_mmio_write_combining(bar.address, bar.size);
    int passed = memory && page_round_trip((volatile uint64_t *)memory) &&
                 page_round_trip((volatile uint64_t *)(memory + bar.size - PAGE_SIZE_BYTES));
    if (memory) vmm_unmap_mmio(memory);
    char buffer[GPU_TEST_DETAIL_CAPACITY];
    text_t detail = TEXT_INITIALIZER(buffer);
    gpu_test_append_size(&detail, bar.size);
    text_append(&detail, passed ? " 64-bit prefetchable BAR mapped write-combining, first and last page written and read back"
                                : " BAR could not be mapped or did not read back");
    gpu_test_report(&subject, "vram", passed ? GPU_TEST_PASS : GPU_TEST_FAIL, detail.buffer);
}

void gpu_synthetic_test_run(void) {
    for (int index = 0; index < pci_device_count(); index++) {
        const pci_device_t *device = pci_device_at(index);
        if (device->vendor_id == EDU_VENDOR && device->device_id == EDU_DEVICE) edu_test(device);
        if (device->vendor_id == IVSHMEM_VENDOR && device->device_id == IVSHMEM_DEVICE) ivshmem_test(device);
    }
}
