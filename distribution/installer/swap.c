/* distribution/installer/swap.c — the first page of a swap area as util-linux mkswap writes it (Linux include/linux/swap.h, union swap_header). */
#include "swap.h"
#include "byte_order.h"
#include "runtime.h"

#define SWAP_PAGE_BYTES        4096
#define HEADER_INFO_OFFSET     1024    /* after the boot block */
#define VERSION_OFFSET         (HEADER_INFO_OFFSET + 0)
#define LAST_PAGE_OFFSET       (HEADER_INFO_OFFSET + 4)
#define UUID_OFFSET            (HEADER_INFO_OFFSET + 12)
#define LABEL_OFFSET           (HEADER_INFO_OFFSET + 28)
#define LABEL_BYTES            16
#define SWAP_VERSION           1
#define SIGNATURE              "SWAPSPACE2"
#define SIGNATURE_BYTES        10
#define LAST_PAGE_MAXIMUM      0xFFFFFFFFull
#define MINIMUM_PAGES          10      /* mkswap refuses fewer */

static uint8_t header_page[SWAP_PAGE_BYTES];

int swap_format(const block_file_t *partition, const char *label) {
    uint64_t pages = partition->byte_count / SWAP_PAGE_BYTES;
    if (pages < MINIMUM_PAGES) return -1;
    memset(header_page, 0, sizeof(header_page));
    store_little_endian32(header_page + VERSION_OFFSET, SWAP_VERSION);
    store_little_endian32(header_page + LAST_PAGE_OFFSET, (uint32_t)(pages - 1 > LAST_PAGE_MAXIMUM ? LAST_PAGE_MAXIMUM : pages - 1));
    if (guid_generate(header_page + UUID_OFFSET) < 0) return -1;
    for (int index = 0; index < LABEL_BYTES - 1 && label[index]; index++) header_page[LABEL_OFFSET + index] = (uint8_t)label[index];
    memcpy(header_page + SWAP_PAGE_BYTES - SIGNATURE_BYTES, SIGNATURE, SIGNATURE_BYTES);
    if (block_file_write(partition, 0, header_page, SWAP_PAGE_BYTES) < 0) return -1;
    return block_file_flush(partition);
}
