/* kernel/mm/reclaim/swap/swap_disk.c — swap partitions: Linux SWAPSPACE2 header, pages encrypted with a per-boot random key. */
#include "swap_disk.h"
#include "swap.h"
#include "mm/heap/heap.h"
#include "lib/crypto/primitives/chacha20.h"
#include "lib/crypto/random.h"
#include "lib/locks/sleep_lock.h"
#include "hal/platform/serial.h"
#include "compatibility/linux/linux_uapi.h"

#define PAGE_BYTES           4096
#define SIGNATURE_OFFSET     4086                 /* "SWAPSPACE2" ends the first page */
#define SIGNATURE_LENGTH     10
#define HEADER_VERSION       1
#define HEADER_INFO_OFFSET   1024                 /* after the boot block: version, last_page, nr_badpages */
#define BAD_PAGES_OFFSET     1536                 /* after uuid, volume name and padding */
#define BAD_PAGES_MAXIMUM    ((SIGNATURE_OFFSET - BAD_PAGES_OFFSET) / 4)   /* Linux MAX_SWAP_BADPAGES */
#define KILOBYTES_PER_PAGE   4

typedef struct {
    block_device_t *device;
    uint32_t        sectors_per_page;
    uint8_t        *buffer;                       /* SWAP_READAHEAD_PAGES pages of ciphertext */
    sleep_lock_t    lock;                         /* the buffer, across the sleeping block I/O */
} swap_disk_t;

static uint8_t  encryption_key[CHACHA20_KEY_BYTES];
static int      encryption_key_ready;
static sleep_lock_t encryption_key_lock = SLEEP_LOCK_INITIALIZER;
static uint64_t write_counter;                    /* each write gets a fresh nonce, so no keystream is used twice */

/* ChaCha20 with nonce (write number, 0): the same call encrypts and decrypts. */
static void page_crypt(uint8_t *destination, const uint8_t *source, uint64_t write_number) {
    uint8_t nonce[CHACHA20_NONCE_BYTES] = { 0 };
    for (int byte = 0; byte < 8; byte++) nonce[byte] = (uint8_t)(write_number >> (8 * byte));
    uint8_t stream[CHACHA20_BLOCK_BYTES];
    for (uint32_t block = 0; block < PAGE_BYTES / CHACHA20_BLOCK_BYTES; block++) {
        chacha20_block(encryption_key, block, nonce, stream);
        for (uint32_t byte = 0; byte < CHACHA20_BLOCK_BYTES; byte++) {
            uint32_t offset = block * CHACHA20_BLOCK_BYTES + byte;
            destination[offset] = source[offset] ^ stream[byte];
        }
    }
}

static int disk_write(swap_area_t *area, uint64_t slot, const void *page) {
    swap_disk_t *disk = swap_backend_data(area);
    uint64_t *write_number = swap_backend_slot(area, slot);
    sleep_lock_acquire(&disk->lock);
    *write_number = __atomic_add_fetch(&write_counter, 1, __ATOMIC_RELAXED);   /* two disks write at once */
    page_crypt(disk->buffer, page, *write_number);
    int result = block_write(disk->device, slot * disk->sectors_per_page, disk->sectors_per_page, disk->buffer);
    sleep_lock_release(&disk->lock);
    return result < 0 ? -1 : 0;
}

static int disk_read(swap_area_t *area, uint64_t slot, void *const *pages, uint32_t count) {
    swap_disk_t *disk = swap_backend_data(area);
    sleep_lock_acquire(&disk->lock);
    int result = block_read(disk->device, slot * disk->sectors_per_page, count * disk->sectors_per_page, disk->buffer);
    for (uint32_t index = 0; result >= 0 && index < count; index++)
        page_crypt(pages[index], disk->buffer + index * PAGE_BYTES, *(uint64_t *)swap_backend_slot(area, slot + index));
    sleep_lock_release(&disk->lock);
    return result < 0 ? -1 : 0;
}

static void disk_destroy(swap_area_t *area) {
    swap_disk_t *disk = swap_backend_data(area);
    block_device_unclaim(disk->device);
    block_device_release(disk->device);
    kfree(disk->buffer);
    kfree(disk);
}

static const swap_backend_t disk_backend = {
    .type = "partition", .slot_bytes = sizeof(uint64_t), .sleeps = 1,
    .write = disk_write, .read = disk_read, .destroy = disk_destroy,   /* no release: discard (TRIM) is MEM-10 */
};

static uint32_t header_word(const uint8_t *header, uint32_t offset) {
    return (uint32_t)header[offset] | (uint32_t)header[offset + 1] << 8 | (uint32_t)header[offset + 2] << 16 |
           (uint32_t)header[offset + 3] << 24;
}

/* Linux read_swap_header: signature, version 1, last_page within the device, at most 637 bad pages. */
static int header_check(const uint8_t *header, uint64_t device_pages, swap_area_description_t *description) {
    static const char signature[SIGNATURE_LENGTH] = { 'S', 'W', 'A', 'P', 'S', 'P', 'A', 'C', 'E', '2' };
    for (int byte = 0; byte < SIGNATURE_LENGTH; byte++)
        if (header[SIGNATURE_OFFSET + byte] != (uint8_t)signature[byte]) return -EINVAL;
    uint32_t last_page = header_word(header, HEADER_INFO_OFFSET + 4);
    uint32_t bad_count = header_word(header, HEADER_INFO_OFFSET + 8);
    if (header_word(header, HEADER_INFO_OFFSET) != HEADER_VERSION || bad_count > BAD_PAGES_MAXIMUM || last_page < 1) return -EINVAL;
    description->slot_count = (uint64_t)last_page + 1 < device_pages ? (uint64_t)last_page + 1 : device_pages;
    description->bad_slots = (const uint32_t *)(header + BAD_PAGES_OFFSET);
    description->bad_count = bad_count;
    return 0;
}

static swap_disk_t *disk_create(block_device_t *device) {
    swap_disk_t *disk = kmalloc(sizeof(*disk));
    uint8_t *buffer = kmalloc(SWAP_READAHEAD_PAGES * PAGE_BYTES);
    if (!disk || !buffer) {
        kfree(disk);
        kfree(buffer);
        return NULL;
    }
    *disk = (swap_disk_t){ .device = device, .sectors_per_page = PAGE_BYTES / device->sector_size, .buffer = buffer,
                           .lock = SLEEP_LOCK_INITIALIZER };
    return disk;
}

/* Made once, by the first swapon; two at once both wait for it under the key lock. */
static void encryption_key_prepare(void) {
    sleep_lock_acquire(&encryption_key_lock);
    if (!encryption_key_ready) {
        random_bytes(encryption_key, sizeof(encryption_key));
        encryption_key_ready = 1;
    }
    sleep_lock_release(&encryption_key_lock);
}

int swap_disk_open(block_device_t *device, const char *name, int32_t priority) {
    if (PAGE_BYTES % device->sector_size) return -EINVAL;
    if (!block_device_claim(device)) return -EBUSY;
    swap_disk_t *disk = disk_create(device);
    if (!disk) {
        block_device_unclaim(device);
        return -ENOMEM;
    }
    block_device_retain(device);   /* the header read sleeps, and an unplugged disk's slot must never lead the area to a new disk */
    swap_area_description_t description = { .name = name, .backend = &disk_backend, .backend_data = disk, .priority = priority };
    int result = block_read(device, 0, disk->sectors_per_page, disk->buffer) < 0 ? -EIO : 0;
    if (result == 0) result = header_check(disk->buffer, device->sector_count / disk->sectors_per_page, &description);
    if (result == 0) encryption_key_prepare();
    if (result == 0) result = swap_area_add(&description);
    if (result < 0) {
        block_device_release(device);
        block_device_unclaim(device);
        kfree(disk->buffer);
        kfree(disk);
        return result;
    }
    serial_puts("[SWAP] ");
    serial_puts(name);
    serial_puts(": ");
    serial_put_decimal((description.slot_count - 1) * KILOBYTES_PER_PAGE);
    serial_puts(" kB, encrypted\n");
    return result;
}
