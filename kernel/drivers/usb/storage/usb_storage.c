/* kernel/drivers/usb/storage/usb_storage.c — USB mass storage: Bulk-Only Transport with reset recovery, SCSI 10- and 16-byte disk commands, registered as a kernel/block disk. */
#include "usb_storage.h"
#include "block/block.h"
#include "core/boot_parameters.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define USB_CLASS_MASS_STORAGE       8
#define STORAGE_SUBCLASS_SCSI        6
#define STORAGE_PROTOCOL_BULK_ONLY   0x50
#define COMMAND_BLOCK_SIGNATURE      0x43425355u
#define COMMAND_STATUS_SIGNATURE     0x53425355u
#define COMMAND_BLOCK_SIZE           31
#define COMMAND_STATUS_SIZE          13
#define COMMAND_STATUS_OFFSET        64
#define COMMAND_FLAG_DATA_IN         0x80
#define COMMAND_STATUS_PHASE_ERROR   2
#define COMMAND_TRANSPORT_ERROR      (-2)          /* the device lost Bulk-Only sync: reset recovery needed */
#define BULK_ONLY_MASS_STORAGE_RESET 0xFF
#define SCSI_TEST_UNIT_READY         0x00
#define SCSI_INQUIRY                 0x12
#define INQUIRY_REPLY_LENGTH         36
#define INQUIRY_REMOVABLE_BYTE       1
#define INQUIRY_REMOVABLE_BIT        0x80
#define INQUIRY_VENDOR_OFFSET        8
#define INQUIRY_VENDOR_LENGTH        8
#define INQUIRY_PRODUCT_OFFSET       16
#define INQUIRY_PRODUCT_LENGTH       16
#define SCSI_READ_CAPACITY_10        0x25
#define SCSI_READ_10                 0x28
#define SCSI_WRITE_10                0x2A
#define SCSI_SYNCHRONIZE_CACHE_10    0x35
#define SCSI_SERVICE_ACTION_IN_16    0x9E
#define SCSI_READ_CAPACITY_16        0x10
#define SCSI_READ_16                 0x88
#define SCSI_WRITE_16                0x8A
#define SCSI_COMMAND_LENGTH_16       16
#define CAPACITY_16_REPLY_LENGTH     32
#define SCSI_COMMAND_LENGTH_6        6
#define SCSI_COMMAND_LENGTH_10       10
#define READ_CAPACITY_LENGTH         8
#define STORAGE_MAXIMUM_DEVICES      4
#define STORAGE_MAXIMUM_SECTORS      0xFFFF        /* READ(10)/WRITE(10) transfer length field */
#define STORAGE_READY_ATTEMPTS       5
#define STORAGE_READY_RETRY_TICKS    10
#define TRB_BOUNDARY                 0x10000ull    /* one transfer TRB must not cross a 64 KB boundary */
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
    const uint8_t *command;
    uint8_t  command_length;
    uint8_t  data_in;
    uint32_t data_length;
    uint64_t data_physical;
} scsi_request_t;

typedef struct {
    usb_device_t *device;
    uint8_t  interface_number;
    uint8_t  bulk_in;
    uint8_t  bulk_out;
    uint8_t  corrupt_next_command;   /* fault self-test: the next command block gets a bad signature */
    uint32_t next_tag;
    uint8_t *command_page;       /* command block at 0, command status at COMMAND_STATUS_OFFSET, small replies after */
    uint64_t command_page_physical;
    uint64_t sector_count;
    uint32_t sector_size;
    block_device_t *block_device;
} usb_storage_device_t;

#define REPLY_OFFSET                 128

static usb_storage_device_t *storage_devices[STORAGE_MAXIMUM_DEVICES];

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

/* The data phase may be split into several bulk transfers; a short IN packet ends it early. */
static int data_phase(usb_storage_device_t *storage, uint8_t endpoint_address, uint64_t physical, uint32_t length) {
    while (length) {
        uint32_t chunk = (uint32_t)(TRB_BOUNDARY - (physical & (TRB_BOUNDARY - 1)));
        if (chunk > length) chunk = length;
        int transferred = bulk_transfer(storage, endpoint_address, physical, chunk);
        if (transferred < 0) return transferred;
        if ((uint32_t)transferred < chunk) return 0;
        physical += chunk;
        length -= chunk;
    }
    return 0;
}

static void command_block_build(usb_storage_device_t *storage, const scsi_request_t *request) {
    command_block_wrapper_t *block = (command_block_wrapper_t *)storage->command_page;
    uint8_t *raw_block = storage->command_page;
    for (int offset = 0; offset < COMMAND_BLOCK_SIZE; offset++) raw_block[offset] = 0;
    block->signature = COMMAND_BLOCK_SIGNATURE;
    block->tag = ++storage->next_tag;
    block->data_transfer_length = request->data_length;
    block->flags = request->data_in ? COMMAND_FLAG_DATA_IN : 0;
    block->command_length = request->command_length;
    usb_memory_copy(block->command, request->command, request->command_length);
    if (storage->corrupt_next_command) {
        storage->corrupt_next_command = 0;
        block->signature = ~COMMAND_BLOCK_SIGNATURE;
        serial_puts("[USB] fault self-test: sending a command block with a bad signature\n");
    }
}

static int scsi_command_once(usb_storage_device_t *storage, const scsi_request_t *request) {
    command_block_build(storage, request);
    if (bulk_transfer(storage, storage->bulk_out, storage->command_page_physical, COMMAND_BLOCK_SIZE) != COMMAND_BLOCK_SIZE)
        return COMMAND_TRANSPORT_ERROR;
    // A failed data phase still ends with the CSW (Bulk-Only 6.7.2), unless the transfer could not be stopped at all.
    uint8_t data_endpoint = request->data_in ? storage->bulk_in : storage->bulk_out;
    if (request->data_length && data_phase(storage, data_endpoint, request->data_physical, request->data_length) == XHCI_TRANSFER_STUCK)
        return BLOCK_TRANSFER_DEVICE_STUCK;
    if (bulk_transfer(storage, storage->bulk_in, storage->command_page_physical + COMMAND_STATUS_OFFSET, COMMAND_STATUS_SIZE)
        != COMMAND_STATUS_SIZE) return COMMAND_TRANSPORT_ERROR;
    const command_block_wrapper_t *block = (const command_block_wrapper_t *)storage->command_page;
    const command_status_wrapper_t *status = (const command_status_wrapper_t *)(storage->command_page + COMMAND_STATUS_OFFSET);
    if (status->signature != COMMAND_STATUS_SIGNATURE || status->tag != block->tag || status->status == COMMAND_STATUS_PHASE_ERROR)
        return COMMAND_TRANSPORT_ERROR;
    // A residue means a short transfer: the bounce buffer would hand back stale bytes.
    return status->status == 0 && !status->data_residue ? 0 : -1;
}

/* Bulk-Only 5.3.4: Mass Storage Reset, then clear both bulk halts; the device waits for a new command block. */
static int reset_recovery(usb_storage_device_t *storage) {
    if (usb_control_transfer(storage->device, USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_INTERFACE,
                             BULK_ONLY_MASS_STORAGE_RESET, 0, storage->interface_number, 0) < 0) {
        serial_puts("[USB] mass storage: Bulk-Only reset failed\n");
        return -1;
    }
    endpoint_halt_clear(storage, storage->bulk_in);
    endpoint_halt_clear(storage, storage->bulk_out);
    serial_puts("[USB] mass storage: Bulk-Only reset recovery done, retrying the command\n");
    return 0;
}

static int scsi_command(usb_storage_device_t *storage, const scsi_request_t *request) {
    int result = scsi_command_once(storage, request);
    if (result != COMMAND_TRANSPORT_ERROR) return result;
    if (reset_recovery(storage) != 0) return -1;
    result = scsi_command_once(storage, request);
    return result == COMMAND_TRANSPORT_ERROR ? -1 : result;
}

static int unit_wait_ready(usb_storage_device_t *storage) {
    const uint8_t command[SCSI_COMMAND_LENGTH_6] = { SCSI_TEST_UNIT_READY };
    for (int attempt = 0; attempt < STORAGE_READY_ATTEMPTS; attempt++) {
        if (scsi_command(storage, &(scsi_request_t){ .command = command, .command_length = sizeof(command) }) == 0) return 0;
        xhci_sleep_ticks(STORAGE_READY_RETRY_TICKS);
    }
    return -1;
}

static int capacity_read(usb_storage_device_t *storage) {
    const uint8_t command[SCSI_COMMAND_LENGTH_10] = { SCSI_READ_CAPACITY_10 };
    const uint8_t extended[SCSI_COMMAND_LENGTH_16] = {
        SCSI_SERVICE_ACTION_IN_16, SCSI_READ_CAPACITY_16, [13] = CAPACITY_16_REPLY_LENGTH
    };
    scsi_request_t request = { .command = command, .command_length = sizeof(command), .data_in = 1,
                               .data_length = READ_CAPACITY_LENGTH, .data_physical = storage->command_page_physical + REPLY_OFFSET };
    const uint8_t *reply = storage->command_page + REPLY_OFFSET;
    if (scsi_command(storage, &request) != 0) return -1;
    uint64_t last_sector = big_endian_read32(reply);
    if (last_sector == UINT32_MAX) {
        request.command = extended;
        request.command_length = sizeof(extended);
        request.data_length = CAPACITY_16_REPLY_LENGTH;
        if (scsi_command(storage, &request) != 0) return -1;
        last_sector = ((uint64_t)big_endian_read32(reply) << 32) | big_endian_read32(reply + 4);
        reply += 4;
    }
    storage->sector_size = big_endian_read32(reply + 4);
    if (!storage->sector_size || last_sector >= UINT64_MAX / storage->sector_size) return -1;
    storage->sector_count = last_sector + 1;
    return 0;
}

/* Standard INQUIRY: vendor and product name the model, RMB fills removable; a device that refuses it still works. */
static void inquiry_read(usb_storage_device_t *storage, block_device_t *description) {
    const uint8_t command[SCSI_COMMAND_LENGTH_6] = { SCSI_INQUIRY, [4] = INQUIRY_REPLY_LENGTH };
    scsi_request_t request = { .command = command, .command_length = sizeof(command), .data_in = 1,
                               .data_length = INQUIRY_REPLY_LENGTH, .data_physical = storage->command_page_physical + REPLY_OFFSET };
    const uint8_t *reply = storage->command_page + REPLY_OFFSET;
    if (scsi_command(storage, &request) != 0) return;
    description->removable = (reply[INQUIRY_REMOVABLE_BYTE] & INQUIRY_REMOVABLE_BIT) != 0;
    block_model_append(description->model, (const char *)reply + INQUIRY_VENDOR_OFFSET, INQUIRY_VENDOR_LENGTH);
    block_model_append(description->model, (const char *)reply + INQUIRY_PRODUCT_OFFSET, INQUIRY_PRODUCT_LENGTH);
}

static int storage_transfer(usb_storage_device_t *storage, uint64_t first_sector, uint32_t sector_count,
                            const scsi_request_t *data) {
    if (!storage || !sector_count || sector_count > STORAGE_MAXIMUM_SECTORS ||
        first_sector >= storage->sector_count || sector_count > storage->sector_count - first_sector) return -1;
    uint8_t command[SCSI_COMMAND_LENGTH_16] = { 0 };
    scsi_request_t request = *data;
    request.command = command;
    request.data_length = sector_count * storage->sector_size;
    if (first_sector + sector_count - 1 > UINT32_MAX) {
        command[0] = request.data_in ? SCSI_READ_16 : SCSI_WRITE_16;
        big_endian_write32(command + 2, (uint32_t)(first_sector >> 32));
        big_endian_write32(command + 6, (uint32_t)first_sector);
        big_endian_write32(command + 10, sector_count);
        request.command_length = SCSI_COMMAND_LENGTH_16;
    } else {
        command[0] = request.data_in ? SCSI_READ_10 : SCSI_WRITE_10;
        big_endian_write32(command + 2, (uint32_t)first_sector);
        command[7] = (uint8_t)(sector_count >> 8);
        command[8] = (uint8_t)sector_count;
        request.command_length = SCSI_COMMAND_LENGTH_10;
    }
    return scsi_command(storage, &request);
}

static int storage_read(block_device_t *block_device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    scsi_request_t request = { .data_physical = buffer_physical_address, .data_in = 1 };
    return storage_transfer(block_device->driver_data, first_sector, sector_count, &request);
}

static int storage_write(block_device_t *block_device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    scsi_request_t request = { .data_physical = buffer_physical_address, .data_in = 0 };
    return storage_transfer(block_device->driver_data, first_sector, sector_count, &request);
}

/* Writes the device's volatile cache to the medium; a device without a cache may reject it, which counts as done. */
static int storage_flush(block_device_t *block_device) {
    usb_storage_device_t *storage = block_device->driver_data;
    if (!storage) return -1;
    const uint8_t command[SCSI_COMMAND_LENGTH_10] = { SCSI_SYNCHRONIZE_CACHE_10 };
    scsi_command(storage, &(scsi_request_t){ .command = command, .command_length = sizeof(command) });
    return 0;
}

/* Unregistering waits for the block request in flight, so nothing touches the device state after this. */
static void storage_disconnect(void *driver_data) {
    usb_storage_device_t *storage = driver_data;
    if (storage->block_device) block_device_unregister(storage->block_device);
    for (int index = 0; index < STORAGE_MAXIMUM_DEVICES; index++)
        if (storage_devices[index] == storage) storage_devices[index] = NULL;
    if (storage->command_page) dma_free(storage->command_page_physical, 1);
    kfree(storage);
}

static int storage_start(usb_storage_device_t *storage, const usb_interface_t *interface) {
    if (usb_endpoint_open(storage->device, usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_BULK, 1)) != 0
        || usb_endpoint_open(storage->device, usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_BULK, 0)) != 0) return -1;
    return unit_wait_ready(storage);
}

static int storage_reset_resume(void *driver_data, const usb_interface_t *interface) {
    return storage_start(driver_data, interface);
}

static void *storage_probe(usb_device_t *device, const usb_interface_t *interface) {
    if (interface->descriptor.interface_subclass != STORAGE_SUBCLASS_SCSI
        || interface->descriptor.interface_protocol != STORAGE_PROTOCOL_BULK_ONLY) return NULL;
    const usb_endpoint_descriptor_t *bulk_in = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_BULK, 1);
    const usb_endpoint_descriptor_t *bulk_out = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_BULK, 0);
    int free_index = 0;
    while (free_index < STORAGE_MAXIMUM_DEVICES && storage_devices[free_index]) free_index++;
    if (!bulk_in || !bulk_out || free_index == STORAGE_MAXIMUM_DEVICES) return NULL;

    usb_storage_device_t *storage = kmalloc(sizeof(usb_storage_device_t));
    if (!storage) return NULL;
    uint8_t *bytes = (uint8_t *)storage;
    for (size_t offset = 0; offset < sizeof(*storage); offset++) bytes[offset] = 0;
    storage->device = device;
    storage->interface_number = interface->descriptor.interface_number;
    storage->bulk_in = bulk_in->endpoint_address;
    storage->bulk_out = bulk_out->endpoint_address;
    storage->command_page = xhci_dma_allocate(device->controller, 1, &storage->command_page_physical);
    if (!storage->command_page || storage_start(storage, interface) != 0 || capacity_read(storage) != 0) {
        serial_puts("[USB] mass storage setup failed\n");
        storage_disconnect(storage);
        return NULL;
    }
    storage_devices[free_index] = storage;
    storage->corrupt_next_command = (uint8_t)boot_parameters_self_test("faults");
    block_device_t description = {
        .driver_name = "USB-storage",
        .sector_size = storage->sector_size,
        .sector_count = storage->sector_count,
        .maximum_sectors_per_transfer = STORAGE_MAXIMUM_SECTORS,
        .read = storage_read,
        .write = storage_write,
        .flush = storage_flush,
        .driver_data = storage,
    };
    block_device_name_with_letter(description.name, "sd");
    inquiry_read(storage, &description);
    storage->block_device = block_device_register(&description);
    if (!storage->block_device) {
        serial_puts("[USB] mass storage: block device not registered\n");
        storage_disconnect(storage);
        return NULL;
    }
    return storage;
}

const usb_class_driver_t usb_storage_driver = {
    .interface_class = USB_CLASS_MASS_STORAGE,
    .probe = storage_probe,
    .disconnect = storage_disconnect,
    .poll = NULL,
    .reset_resume = storage_reset_resume,
};
