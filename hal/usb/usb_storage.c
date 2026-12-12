/* hal/usb/usb_storage.c — USB mass storage: Bulk-Only Transport with SCSI TEST UNIT READY, READ CAPACITY(10), READ(10). */
#include "usb_storage.h"
#include "platform/serial.h"
#include "../../kernel/mm/heap.h"

#define USB_CLASS_MASS_STORAGE       8
#define STORAGE_SUBCLASS_SCSI        6
#define STORAGE_PROTOCOL_BULK_ONLY   0x50
#define COMMAND_BLOCK_SIGNATURE      0x43425355u
#define COMMAND_STATUS_SIGNATURE     0x53425355u
#define COMMAND_BLOCK_SIZE           31
#define COMMAND_STATUS_SIZE          13
#define COMMAND_STATUS_OFFSET        64
#define COMMAND_FLAG_DATA_IN         0x80
#define SCSI_TEST_UNIT_READY         0x00
#define SCSI_READ_CAPACITY_10        0x25
#define SCSI_READ_10                 0x28
#define SCSI_COMMAND_LENGTH_6        6
#define SCSI_COMMAND_LENGTH_10       10
#define READ_CAPACITY_LENGTH         8
#define STORAGE_TRANSFER_PAGES       16
#define STORAGE_TRANSFER_BYTES       (STORAGE_TRANSFER_PAGES * 4096u)
#define STORAGE_READY_ATTEMPTS       5
#define STORAGE_READY_RETRY_TICKS    10
#define STORAGE_SIGNATURE_PREVIEW    24
#define USB_FEATURE_ENDPOINT_HALT    0
#define USB_REQUEST_RECIPIENT_ENDPOINT 0x02

typedef struct __attribute__((packed)) {
    uint32_t signature;
    uint32_t tag;
    uint32_t data_transfer_length;
    uint8_t  flags;
    uint8_t  logical_unit;
    uint8_t  command_length;
    uint8_t  command[16];
} command_block_wrapper_t;

typedef struct __attribute__((packed)) {
    uint32_t signature;
    uint32_t tag;
    uint32_t data_residue;
    uint8_t  status;
} command_status_wrapper_t;

typedef struct {
    usb_device_t *device;
    uint8_t  bulk_in;
    uint8_t  bulk_out;
    uint32_t next_tag;
    uint8_t *command_page;       /* command block at 0, command status at COMMAND_STATUS_OFFSET */
    uint64_t command_page_physical;
    uint8_t *transfer_buffer;
    uint64_t transfer_physical;
    uint64_t sector_count;
    uint32_t sector_size;
} usb_storage_device_t;

static usb_storage_device_t *storage_devices[USB_STORAGE_MAXIMUM_DEVICES];

static uint32_t big_endian_read32(const uint8_t *bytes) {
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | bytes[3];
}

static void big_endian_write32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)(value >> 16);
    bytes[2] = (uint8_t)(value >> 8);
    bytes[3] = (uint8_t)value;
}

/* After a stall the controller side is reset by xHCI; the device side needs CLEAR_FEATURE(ENDPOINT_HALT). */
static void endpoint_halt_clear(usb_storage_device_t *storage, uint8_t endpoint_address) {
    usb_control_transfer(storage->device, USB_REQUEST_RECIPIENT_ENDPOINT, USB_REQUEST_CLEAR_FEATURE,
                         USB_FEATURE_ENDPOINT_HALT, endpoint_address, 0);
}

static int bulk_transfer(usb_storage_device_t *storage, uint8_t endpoint_address, uint64_t physical, uint32_t length) {
    int transferred = xhci_transfer_wait(storage->device->controller, storage->device->slot_id, endpoint_address, physical, length);
    if (transferred < 0) endpoint_halt_clear(storage, endpoint_address);
    return transferred;
}

static int scsi_command(usb_storage_device_t *storage, const uint8_t *command, uint8_t command_length, uint32_t data_length) {
    command_block_wrapper_t *block = (command_block_wrapper_t *)storage->command_page;
    uint8_t *raw_block = storage->command_page;
    for (int offset = 0; offset < COMMAND_BLOCK_SIZE; offset++) raw_block[offset] = 0;
    block->signature = COMMAND_BLOCK_SIGNATURE;
    block->tag = ++storage->next_tag;
    block->data_transfer_length = data_length;
    block->flags = COMMAND_FLAG_DATA_IN;
    block->command_length = command_length;
    usb_memory_copy(block->command, command, command_length);

    if (bulk_transfer(storage, storage->bulk_out, storage->command_page_physical, COMMAND_BLOCK_SIZE) != COMMAND_BLOCK_SIZE) return -1;
    if (data_length) bulk_transfer(storage, storage->bulk_in, storage->transfer_physical, data_length);
    if (bulk_transfer(storage, storage->bulk_in, storage->command_page_physical + COMMAND_STATUS_OFFSET, COMMAND_STATUS_SIZE)
        != COMMAND_STATUS_SIZE) return -1;
    const command_status_wrapper_t *status = (const command_status_wrapper_t *)(storage->command_page + COMMAND_STATUS_OFFSET);
    if (status->signature != COMMAND_STATUS_SIGNATURE || status->tag != block->tag || status->status != 0) return -1;
    return 0;
}

static int unit_wait_ready(usb_storage_device_t *storage) {
    const uint8_t command[SCSI_COMMAND_LENGTH_6] = { SCSI_TEST_UNIT_READY };
    for (int attempt = 0; attempt < STORAGE_READY_ATTEMPTS; attempt++) {
        if (scsi_command(storage, command, sizeof(command), 0) == 0) return 0;
        xhci_sleep_ticks(STORAGE_READY_RETRY_TICKS);
    }
    return -1;
}

static int capacity_read(usb_storage_device_t *storage) {
    const uint8_t command[SCSI_COMMAND_LENGTH_10] = { SCSI_READ_CAPACITY_10 };
    if (scsi_command(storage, command, sizeof(command), READ_CAPACITY_LENGTH) != 0) return -1;
    storage->sector_count = (uint64_t)big_endian_read32(storage->transfer_buffer) + 1;
    storage->sector_size = big_endian_read32(storage->transfer_buffer + 4);
    return storage->sector_size ? 0 : -1;
}

/* Reads into transfer_buffer; READ(10) limits the device to 2^32 sectors (see docs/drivers/usb.md). */
static int sectors_read_to_transfer_buffer(usb_storage_device_t *storage, uint32_t first_sector, uint16_t sector_count) {
    uint8_t command[SCSI_COMMAND_LENGTH_10] = { SCSI_READ_10 };
    big_endian_write32(&command[2], first_sector);
    command[7] = (uint8_t)(sector_count >> 8);
    command[8] = (uint8_t)sector_count;
    return scsi_command(storage, command, sizeof(command), (uint32_t)sector_count * storage->sector_size);
}

int usb_storage_geometry(int device_index, uint64_t *sector_count, uint32_t *sector_size) {
    if (device_index < 0 || device_index >= USB_STORAGE_MAXIMUM_DEVICES || !storage_devices[device_index]) return -1;
    *sector_count = storage_devices[device_index]->sector_count;
    *sector_size = storage_devices[device_index]->sector_size;
    return 0;
}

int usb_storage_read_sectors(int device_index, uint64_t first_sector, uint32_t sector_count, void *buffer) {
    if (device_index < 0 || device_index >= USB_STORAGE_MAXIMUM_DEVICES || !storage_devices[device_index]) return -1;
    usb_storage_device_t *storage = storage_devices[device_index];
    if (first_sector + sector_count > storage->sector_count) return -1;
    uint32_t sectors_per_chunk = STORAGE_TRANSFER_BYTES / storage->sector_size;
    uint8_t *destination = buffer;
    while (sector_count) {
        uint32_t chunk = sector_count < sectors_per_chunk ? sector_count : sectors_per_chunk;
        if (sectors_read_to_transfer_buffer(storage, (uint32_t)first_sector, (uint16_t)chunk) != 0) return -1;
        usb_memory_copy(destination, storage->transfer_buffer, (size_t)chunk * storage->sector_size);
        destination += (size_t)chunk * storage->sector_size;
        first_sector += chunk;
        sector_count -= chunk;
    }
    return 0;
}

static void storage_disconnect(void *driver_data) {
    usb_storage_device_t *storage = driver_data;
    for (int index = 0; index < USB_STORAGE_MAXIMUM_DEVICES; index++)
        if (storage_devices[index] == storage) storage_devices[index] = NULL;
    if (storage->command_page) xhci_dma_free(storage->command_page_physical, 1);
    if (storage->transfer_buffer) xhci_dma_free(storage->transfer_physical, STORAGE_TRANSFER_PAGES);
    kfree(storage);
}

/* Logs the geometry and the printable start of sector 0, which proves a real read. */
static void storage_log(const usb_storage_device_t *storage) {
    serial_puts("[USB] mass storage ready: ");
    serial_put_decimal(storage->sector_count);
    serial_puts(" sectors of ");
    serial_put_decimal(storage->sector_size);
    serial_puts(" bytes, sector 0 starts \"");
    for (int offset = 0; offset < STORAGE_SIGNATURE_PREVIEW; offset++) {
        char character = (char)storage->transfer_buffer[offset];
        if (character < ' ' || character > '~') break;
        serial_putc(character);
    }
    serial_puts("\"\n");
}

static void *storage_probe(usb_device_t *device, const usb_interface_t *interface) {
    if (interface->descriptor.interface_subclass != STORAGE_SUBCLASS_SCSI
        || interface->descriptor.interface_protocol != STORAGE_PROTOCOL_BULK_ONLY) return NULL;
    const usb_endpoint_descriptor_t *bulk_in = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_BULK, 1);
    const usb_endpoint_descriptor_t *bulk_out = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_BULK, 0);
    int free_index = 0;
    while (free_index < USB_STORAGE_MAXIMUM_DEVICES && storage_devices[free_index]) free_index++;
    if (!bulk_in || !bulk_out || free_index == USB_STORAGE_MAXIMUM_DEVICES) return NULL;

    usb_storage_device_t *storage = kmalloc(sizeof(usb_storage_device_t));
    if (!storage) return NULL;
    uint8_t *bytes = (uint8_t *)storage;
    for (size_t offset = 0; offset < sizeof(*storage); offset++) bytes[offset] = 0;
    storage->device = device;
    storage->bulk_in = bulk_in->endpoint_address;
    storage->bulk_out = bulk_out->endpoint_address;
    storage->command_page = xhci_dma_allocate(1, &storage->command_page_physical);
    storage->transfer_buffer = xhci_dma_allocate(STORAGE_TRANSFER_PAGES, &storage->transfer_physical);
    if (!storage->command_page || !storage->transfer_buffer || usb_endpoint_open(device, bulk_in) != 0
        || usb_endpoint_open(device, bulk_out) != 0 || unit_wait_ready(storage) != 0 || capacity_read(storage) != 0
        || storage->sector_size > STORAGE_TRANSFER_BYTES || sectors_read_to_transfer_buffer(storage, 0, 1) != 0) {
        serial_puts("[USB] mass storage setup failed\n");
        storage_disconnect(storage);
        return NULL;
    }
    storage_devices[free_index] = storage;
    storage_log(storage);
    return storage;
}

const usb_class_driver_t usb_storage_driver = {
    .interface_class = USB_CLASS_MASS_STORAGE,
    .probe = storage_probe,
    .disconnect = storage_disconnect,
    .poll = NULL,
};
