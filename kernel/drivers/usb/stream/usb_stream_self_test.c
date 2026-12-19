/* kernel/drivers/usb/stream/usb_stream_self_test.c — ocarina.self_test=usb-stream: ring wrap, stop, short packet, underrun, unplug (see docs/drivers/usb.md). */
#include "usb_stream_self_test.h"
#include "usb_stream.h"
#include "core/boot_parameters.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define USB_CLASS_AUDIO            1
#define AUDIO_SUBCLASS_STREAMING   2
#define TEST_ALTERNATE_SETTING     1
#define TEST_PACKETS               32
#define TEST_INTERRUPT_INTERVAL    8
#define TEST_WRAP_PACKETS          600      /* more than two passes over a 255-TRB ring */
#define TEST_RING_TRBS             255
#define TEST_UNPLUG_PACKETS        200
#define TEST_SHORT_DIVISOR         2        /* QEMU usb-audio takes only whole 1 ms packets, so a half packet comes back short */

extern volatile uint64_t tick_count;

typedef enum { PHASE_WRAP, PHASE_STOP, PHASE_SHORT, PHASE_PAUSE, PHASE_UNPLUG } test_phase_t;

typedef struct {
    usb_stream_t *stream;
    test_phase_t phase;
    uint64_t filled;                /* sequence number of the next packet fill provides */
    uint64_t short_sequence;        /* the half-length packet, or 0 */
    uint64_t unplug_sequence;       /* streaming resumed here after the underrun */
    uint32_t cancelled;
    uint32_t cancelled_by_stop;
    uint32_t unexpected;
    uint8_t  short_reported, ring_empty_reported, unplug_announced;
} stream_test_t;

static stream_test_t *running_test;

static int test_fill(void *context, uint8_t *data, uint32_t capacity) {
    stream_test_t *test = context;
    if (test->phase == PHASE_PAUSE) return USB_STREAM_NO_DATA;
    for (uint32_t offset = 0; offset < capacity; offset++) data[offset] = 0;   /* silence */
    uint64_t sequence = test->filled++;
    if (test->phase != PHASE_SHORT || test->short_sequence) return (int)capacity;
    test->short_sequence = sequence;
    return (int)(capacity / TEST_SHORT_DIVISOR);
}

static void ring_empty_reported(stream_test_t *test, const usb_stream_packet_t *packet) {
    if (test->phase != PHASE_PAUSE) return;   /* a late USB thread on a busy host also drains the ring: harmless */
    test->ring_empty_reported = 1;
    test->unplug_sequence = packet->sequence;
    test->phase = PHASE_UNPLUG;
    serial_puts("[USB] stream self-test: ring underrun reported after the queue drained, resuming\n");
    usb_stream_start(test->stream);
}

static void packet_checked(stream_test_t *test, const usb_stream_packet_t *packet) {
    if (packet->status == USB_STREAM_PACKET_CANCELLED) test->cancelled++;
    if (packet->status == USB_STREAM_PACKET_MISSED || packet->status == USB_STREAM_PACKET_ERROR) test->unexpected++;
    if (packet->status == USB_STREAM_PACKET_SHORT && test->short_sequence && packet->sequence == test->short_sequence) {
        test->short_reported = 1;
        test->phase = PHASE_PAUSE;
        serial_puts("[USB] stream self-test: short packet reported in order\n");
    }
}

static void test_complete(void *context, const usb_stream_packet_t *packet) {
    stream_test_t *test = context;
    if (packet->status == USB_STREAM_RING_EMPTY) { ring_empty_reported(test, packet); return; }
    packet_checked(test, packet);
    if (test->phase == PHASE_WRAP && packet->sequence + 1 >= TEST_WRAP_PACKETS) test->phase = PHASE_STOP;
    if (test->phase == PHASE_UNPLUG && !test->unplug_announced && packet->sequence >= test->unplug_sequence + TEST_UNPLUG_PACKETS) {
        test->unplug_announced = 1;
        serial_puts("[USB] stream self-test: streaming, unplug the device now\n");
    }
}

/* Stop and restart need command completions, so they run here on the USB thread, not in a callback. */
static void test_poll(void) {
    stream_test_t *test = running_test;
    if (!test || test->phase != PHASE_STOP) return;
    uint32_t cancelled_before = test->cancelled;
    uint64_t started = tick_count;
    int stopped = usb_stream_stop(test->stream) == 0;
    test->cancelled_by_stop = test->cancelled - cancelled_before;
    serial_puts("[USB] stream self-test: ");
    serial_put_decimal(test->filled);
    serial_puts(" packets over ");
    serial_put_decimal(test->filled / TEST_RING_TRBS);
    serial_puts(" ring passes, stop ");
    serial_puts(stopped ? "cancelled " : "FAILED with ");
    serial_put_decimal(test->cancelled_by_stop);
    serial_puts(" queued packets in ");
    serial_put_decimal(tick_count - started);
    serial_puts(" ticks\n");
    test->phase = PHASE_SHORT;
    if (usb_stream_start(test->stream) != 0) test->unexpected++;
}

static void *test_probe(usb_device_t *device, const usb_interface_t *interface) {
    if (!boot_parameters_self_test("usb-stream") || interface->descriptor.interface_subclass != AUDIO_SUBCLASS_STREAMING || running_test)
        return NULL;
    usb_stream_endpoint_t endpoint = { interface->descriptor.interface_number, TEST_ALTERNATE_SETTING, { { 0 }, 0, 0, 0 } };
    usb_descriptor_range_t device_configuration = usb_device_configuration(device), range;
    if (usb_alternate_setting_find(&device_configuration, endpoint.interface_number, TEST_ALTERNATE_SETTING, &range) != 0
        || usb_alternate_setting_endpoint(&range, USB_TRANSFER_TYPE_ISOCHRONOUS, 0, &endpoint.endpoint) != 0) return NULL;
    stream_test_t *test = kmalloc(sizeof(stream_test_t));
    if (!test) return NULL;
    *test = (stream_test_t){ 0 };
    usb_stream_configuration_t configuration = { test_fill, test_complete, test, TEST_PACKETS, TEST_INTERRUPT_INTERVAL };
    test->stream = usb_stream_open(device, &endpoint, &configuration);
    if (!test->stream || usb_stream_start(test->stream) != 0) {
        serial_puts("[USB] stream self-test FAILED: stream did not open\n");
        if (test->stream) usb_stream_close(test->stream);
        kfree(test);
        return NULL;
    }
    serial_puts("[USB] stream self-test: isochronous OUT, ");
    serial_put_decimal(endpoint.endpoint.bytes_per_interval);
    serial_puts(" bytes per service interval\n");
    running_test = test;
    return test;
}

static void test_disconnect(void *driver_data) {
    stream_test_t *test = driver_data;
    usb_stream_close(test->stream);
    uint32_t cancelled_at_unplug = test->cancelled - test->cancelled_by_stop;   /* the slot teardown cancelled them before this */
    serial_puts("[USB] stream self-test: unplugged under load, ");
    serial_put_decimal(cancelled_at_unplug);
    serial_puts(" queued packets cancelled, stream closed\n");
    int passed = test->cancelled_by_stop && cancelled_at_unplug && test->short_reported && test->ring_empty_reported
              && test->unplug_announced && !test->unexpected;
    serial_puts(passed ? "[USB] stream self-test passed\n" : "[USB] stream self-test FAILED\n");
    running_test = NULL;
    kfree(test);
}

const usb_class_driver_t usb_stream_self_test_driver = {
    .interface_class = USB_CLASS_AUDIO,
    .probe = test_probe,
    .disconnect = test_disconnect,
    .poll = test_poll,
};
