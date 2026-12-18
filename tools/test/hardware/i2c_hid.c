/* Exercise the real message validation and descriptor parser with a single-threaded host adapter. */
#include <assert.h>
#include "drivers/i2c/hid/i2c_hid.h"
#include "compatibility/linux/linux_uapi.h"

static int transfer_result;
static uint16_t version;
static unsigned transfers;

void wait_queue_wait_exclusive(wait_queue_t *queue, int (*condition)(void *), void *context) {
    (void)queue;
    assert(condition(context));
}

void wait_queue_hand_off(wait_queue_t *queue, void (*no_waiter)(void *), void *context) {
    (void)queue;
    no_waiter(context);
}

static int transfer(i2c_adapter_t *adapter, i2c_message_t *messages, uint32_t count) {
    assert(adapter->lock.locked && count == 2);
    assert(messages[0].address == 0x2c && messages[1].address == 0x2c);
    assert(!messages[0].flags && messages[1].flags == I2C_M_RD);
    assert(messages[0].length == 2 && messages[0].buffer[0] == 0xcd && messages[0].buffer[1] == 0xab);
    assert(messages[1].length == 30);
    i2c_hid_descriptor_t *reply = (void *)messages[1].buffer;
    *reply = (i2c_hid_descriptor_t){ .length = 30, .version = version, .report_length = 128, .vendor = 0x1234 };
    transfers++;
    return transfer_result;
}

int main(void) {
    i2c_adapter_t adapter = { .transfer = transfer, .lock = SLEEP_LOCK_INITIALIZER };
    i2c_client_t client = { .adapter = &adapter, .address = 0x2c };
    i2c_hid_descriptor_t descriptor = {0};
    transfer_result = -ETIMEDOUT;
    assert(i2c_hid_read_descriptor(&client, 0xabcd, &descriptor) == -ETIMEDOUT);
    transfer_result = -ENXIO;
    assert(i2c_hid_read_descriptor(&client, 0xabcd, &descriptor) == -ENXIO);
    transfer_result = 1;
    assert(i2c_hid_read_descriptor(&client, 0xabcd, &descriptor) == -EIO);
    transfer_result = 2;
    assert(i2c_hid_read_descriptor(&client, 0xabcd, &descriptor) == -EPROTO);
    assert(!descriptor.vendor);
    version = 0x100;
    assert(!i2c_hid_read_descriptor(&client, 0xabcd, &descriptor));
    assert(descriptor.vendor == 0x1234);
    client.address = 0x80;
    assert(i2c_hid_read_descriptor(&client, 0xabcd, &descriptor) == -EINVAL);
    assert(transfers == 5 && !adapter.lock.locked);
    return 0;
}
