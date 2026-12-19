/* kernel/drivers/audio/usb/usb_audio.c — USB Audio Class 1 and 2 driver: one ALSA card per Audio Control interface, hot-unplug (see docs/drivers/audio.md). */
#include "usb_audio.h"
#include "usb_audio_driver.h"
#include "core/boot_parameters.h"
#include "mm/heap/heap.h"

#define USB_CLASS_AUDIO              1
#define AUDIO_SUBCLASS_CONTROL       1
#define SAMPLING_FREQUENCY_SELECTOR  0x01
#define UAC2_RANGE_COUNT_BYTES       2
#define UAC2_RATE_SUBRANGE_BYTES     12        /* dMIN, dMAX, dRES */
#define UAC2_RATE_FIELD_BYTES        4

static uint32_t read32(const uint8_t *bytes) {
    return (uint32_t)(bytes[0] | bytes[1] << 8 | bytes[2] << 16 | (uint32_t)bytes[3] << 24);
}

int usb_audio_request(usb_audio_t *audio, const usb_control_request_t *request) {
    if (request->length > USB_AUDIO_REQUEST_BYTES) return -1;
    return usb_control_transfer_buffer(audio->device, request, audio->request_physical);
}

/* UAC2 RANGE of the sampling frequency: the subrange count first, then every (min, max, resolution) triple. */
static uint32_t clock_rates(usb_audio_t *audio, const usb_audio_entity_t *clock) {
    usb_control_request_t request = { USB_REQUEST_DIRECTION_IN | UAC_REQUEST_TYPE_INTERFACE, UAC2_RANGE, SAMPLING_FREQUENCY_SELECTOR << 8,
                                      (uint16_t)(clock->identifier << 8 | audio->topology.control_interface), UAC2_RANGE_COUNT_BYTES };
    if (usb_audio_request(audio, &request) != UAC2_RANGE_COUNT_BYTES) return 0;
    uint32_t count = (uint32_t)(audio->request[0] | audio->request[1] << 8);
    uint32_t fitting = (USB_AUDIO_REQUEST_BYTES - UAC2_RANGE_COUNT_BYTES) / UAC2_RATE_SUBRANGE_BYTES;
    if (count > fitting) count = fitting;
    request.length = (uint16_t)(UAC2_RANGE_COUNT_BYTES + count * UAC2_RATE_SUBRANGE_BYTES);
    int received = usb_audio_request(audio, &request);
    uint32_t rates = 0;
    for (uint32_t index = 0; index < count; index++) {
        uint32_t offset = UAC2_RANGE_COUNT_BYTES + index * UAC2_RATE_SUBRANGE_BYTES;
        if ((int)(offset + UAC2_RATE_SUBRANGE_BYTES) > received) break;
        const uint8_t *subrange = audio->request + offset;
        rates |= usb_audio_rates_between(read32(subrange), read32(subrange + UAC2_RATE_FIELD_BYTES), read32(subrange + 2 * UAC2_RATE_FIELD_BYTES));
    }
    return rates;
}

static void capabilities_fill(usb_audio_t *audio) {
    usb_audio_topology_t *topology = &audio->topology;
    for (uint32_t index = 0; index < topology->alternate_count; index++) {
        usb_audio_alternate_t *alternate = &topology->alternates[index];
        if (topology->version == 2) {
            const usb_audio_entity_t *clock = usb_audio_clock_source(topology, alternate);
            alternate->rates = clock ? clock_rates(audio, clock) : 0;
        }
        if (!alternate->rates) continue;
        sound_card_t *card = &audio->card;
        sound_stream_capabilities_t *capabilities = &card->capabilities[alternate->direction];
        if (!card->has_direction[alternate->direction]) capabilities->channels_minimum = alternate->channels;
        card->has_direction[alternate->direction] = 1;
        capabilities->rates |= alternate->rates;
        capabilities->formats |= SOUND_FORMAT_BIT(alternate->format);
        if (alternate->channels < capabilities->channels_minimum) capabilities->channels_minimum = alternate->channels;
        if (alternate->channels > capabilities->channels_maximum) capabilities->channels_maximum = alternate->channels;
    }
}

static const char *speed_name(uint8_t speed) {
    if (speed >= XHCI_SPEED_SUPER) return "super";
    return speed == XHCI_SPEED_HIGH ? "high" : (speed == XHCI_SPEED_LOW ? "low" : "full");
}

/* Linux snd_usb_audio_create: the product string, else the IDs; the long name adds the vendor and the bus path. */
static void names_fill(usb_audio_t *audio) {
    usb_device_t *device = audio->device;
    if (usb_string_read(device, device->descriptor.product_index, audio->name, sizeof(audio->name)) != 0 || !audio->name[0]) {
        text_t name = TEXT_INITIALIZER(audio->name);
        text_append(&name, "USB Device 0x");
        text_append_hex_short(&name, device->descriptor.vendor_id, 0);
        text_append(&name, ":0x");
        text_append_hex_short(&name, device->descriptor.product_id, 0);
    }
    char manufacturer[USB_AUDIO_NAME_LENGTH];
    usb_string_read(device, device->descriptor.manufacturer_index, manufacturer, sizeof(manufacturer));
    text_t long_name = TEXT_INITIALIZER(audio->long_name);
    if (manufacturer[0]) {
        text_append(&long_name, manufacturer);
        text_append(&long_name, " ");
    }
    text_append(&long_name, audio->name);
    text_append(&long_name, " at usb-");
    text_append(&long_name, device->device.name);
    text_append(&long_name, ", ");
    text_append(&long_name, speed_name(device->location.speed));
    text_append(&long_name, " speed");
}

/* After the unplug, once the last open file is gone. */
static void usb_audio_card_free(sound_card_t *card) {
    usb_audio_t *audio = (usb_audio_t *)card;
    if (audio->request) dma_free(audio->request_physical, 1);
    kfree(audio);
}

static const sound_card_operations_t usb_audio_operations = {
    .stream_prepare = usb_audio_stream_prepare, .stream_start = usb_audio_stream_start, .stream_stop = usb_audio_stream_stop,
    .stream_position = usb_audio_stream_position, .stream_close = usb_audio_stream_close, .control_apply = usb_audio_control_apply,
    .stream_supported = usb_audio_stream_supported, .card_free = usb_audio_card_free,
};

static void card_fill(usb_audio_t *audio, const usb_interface_t *interface) {
    sound_card_t *card = &audio->card;
    card->driver = "USB-Audio";
    card->name = audio->name;
    card->long_name = audio->long_name;
    card->mixer_name = "USB Mixer";
    card->operations = &usb_audio_operations;
    card->driver_data = audio;
    card->dma_limit = DMA_LIMIT_64_BIT;
    card->parent = (device_t *)&interface->device;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        audio->streams[direction] = (usb_audio_stream_state_t){ .card = card, .direction = (uint8_t)direction };
}

/* The usb-stream self-test drives the same QEMU device's streaming interface by itself. */
static void *usb_audio_probe(usb_device_t *device, const usb_interface_t *interface) {
    if (interface->descriptor.interface_subclass != AUDIO_SUBCLASS_CONTROL || boot_parameters_self_test("usb-stream")) return NULL;
    usb_audio_t *audio = kmalloc(sizeof(usb_audio_t));
    if (!audio) return NULL;
    sound_bytes_zero(audio, sizeof(*audio));
    audio->device = device;
    usb_descriptor_range_t configuration = usb_device_configuration(device);
    if (usb_audio_topology_parse(&audio->topology, &configuration, interface->descriptor.interface_number) != 0
        || !(audio->request = xhci_dma_allocate(device->controller, 1, &audio->request_physical))) {
        usb_audio_card_free(&audio->card);
        return NULL;
    }
    capabilities_fill(audio);
    if (!audio->card.has_direction[SOUND_DIRECTION_PLAYBACK] && !audio->card.has_direction[SOUND_DIRECTION_CAPTURE]) {
        usb_audio_card_free(&audio->card);
        return NULL;
    }
    names_fill(audio);
    usb_audio_mixer_create(audio);
    card_fill(audio, interface);
    return sound_card_register(&audio->card) == 0 ? audio : NULL;
}

/* The slot is gone already, so the streams only free their memory; the card itself goes with its last open file. */
static void usb_audio_disconnect(void *driver_data) {
    usb_audio_t *audio = driver_data;
    sound_card_retain(&audio->card);
    sound_card_disconnect(&audio->card);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) usb_audio_stream_close(&audio->card, direction);
    sound_card_put(&audio->card);
}

const usb_class_driver_t usb_audio_driver = {
    .interface_class = USB_CLASS_AUDIO,
    .probe = usb_audio_probe,
    .disconnect = usb_audio_disconnect,
};
