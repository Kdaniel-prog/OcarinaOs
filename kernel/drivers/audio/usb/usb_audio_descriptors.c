/* kernel/drivers/audio/usb/usb_audio_descriptors.c — USB Audio Class 1 and 2 descriptor parser: entities and PCM alternate settings (see docs/drivers/audio.md). */
#include "usb_audio.h"
#include "drivers/audio/alsa/alsa_uapi.h"

#define USB_CLASS_AUDIO              1
#define AUDIO_SUBCLASS_CONTROL       1
#define AUDIO_SUBCLASS_STREAMING     2
#define AUDIO_PROTOCOL_VERSION_1     0x00
#define AUDIO_PROTOCOL_VERSION_2     0x20
#define AC_HEADER                    0x01
#define DESCRIPTOR_CS_INTERFACE      0x24
#define DESCRIPTOR_CS_ENDPOINT       0x25
#define AS_GENERAL                   0x01
#define AS_FORMAT_TYPE               0x02
#define ENDPOINT_GENERAL             0x01
#define FORMAT_TYPE_I                0x01
#define UAC1_FORMAT_PCM              0x0001
#define UAC2_FORMAT_PCM              0x00000001u
#define UAC1_PROCESSING_UNIT         0x07
#define UAC1_EXTENSION_UNIT          0x08
#define UAC2_EFFECT_UNIT             0x07
#define UAC2_PROCESSING_UNIT         0x08
#define UAC2_EXTENSION_UNIT          0x09
#define UAC1_SAMPLING_FREQUENCY_CONTROL 0x01
#define ENDPOINT_SYNCHRONIZATION_MASK   0x0C
#define ENDPOINT_SYNCHRONIZATION_ASYNC  0x04
#define SAMPLE_RATE_BYTES            3
#define SUBTYPE_LENGTH               3       /* bLength, bDescriptorType, bDescriptorSubtype */
#define ENTITY_HEADER_LENGTH         4       /* ... and the entity identifier */
#define BITS_PER_BYTE                8

/* Minimum lengths of the descriptors the parser reads, from the UAC 1.0 and 2.0 specifications. */
#define UAC1_INPUT_TERMINAL_LENGTH   12
#define UAC2_INPUT_TERMINAL_LENGTH   17
#define UAC1_OUTPUT_TERMINAL_LENGTH  9
#define UAC2_OUTPUT_TERMINAL_LENGTH  12
#define UAC1_FEATURE_CONTROLS_OFFSET 6       /* bmaControls after bControlSize */
#define FEATURE_UNIT_TRAILER         1       /* iFeature */
#define UAC2_FEATURE_UNIT_LENGTH     10
#define UAC2_CLOCK_SOURCE_LENGTH     8
#define PROCESSING_UNIT_LENGTH       8
#define UAC2_EFFECT_UNIT_LENGTH      7
#define UNIT_WITH_PINS_LENGTH        5
#define UAC1_AS_GENERAL_LENGTH       7
#define UAC2_AS_GENERAL_LENGTH       16
#define UAC1_FORMAT_TYPE_LENGTH      8
#define UAC2_FORMAT_TYPE_LENGTH      6
#define CS_ENDPOINT_LENGTH           4

static uint16_t read16(const uint8_t *bytes) { return (uint16_t)(bytes[0] | bytes[1] << 8); }
static uint32_t read24(const uint8_t *bytes) { return (uint32_t)(bytes[0] | bytes[1] << 8 | bytes[2] << 16); }
static uint32_t read32(const uint8_t *bytes) { return read24(bytes) | (uint32_t)bytes[3] << 24; }

const usb_audio_entity_t *usb_audio_entity(const usb_audio_topology_t *topology, uint8_t identifier) {
    uint8_t index = topology->entity_index[identifier];
    return index ? &topology->entities[index - 1] : NULL;
}

uint32_t usb_audio_rates_between(uint32_t minimum, uint32_t maximum, uint32_t resolution) {
    uint32_t rates = 0;
    for (uint32_t index = 0; index < SOUND_RATE_COUNT; index++) {
        uint32_t rate = sound_rate_values[index];
        if (rate < minimum || rate > maximum) continue;
        if (resolution ? (rate - minimum) % resolution == 0 : rate == minimum || rate == maximum) rates |= 1u << index;
    }
    return rates;
}

/* Fills the fields every subtype has in a different place; 0 when the descriptor is too short for its subtype. */
static int entity_fields(usb_audio_entity_t *entity, const uint8_t *descriptor, uint8_t version) {
    uint8_t length = descriptor[0], subtype = descriptor[2];
    int two = version == 2;
    switch (subtype) {
    case UAC_INPUT_TERMINAL:
        if (length < (two ? UAC2_INPUT_TERMINAL_LENGTH : UAC1_INPUT_TERMINAL_LENGTH)) return 0;
        entity->terminal_type = read16(descriptor + 4);
        entity->clock = two ? descriptor[7] : 0;
        entity->channels = descriptor[two ? 8 : 7];
        return 1;
    case UAC_OUTPUT_TERMINAL:
        if (length < (two ? UAC2_OUTPUT_TERMINAL_LENGTH : UAC1_OUTPUT_TERMINAL_LENGTH)) return 0;
        entity->terminal_type = read16(descriptor + 4);
        entity->source = descriptor[7];
        entity->clock = two ? descriptor[8] : 0;
        return 1;
    case UAC_FEATURE_UNIT:
        entity->source = descriptor[4];
        if (two) return length >= UAC2_FEATURE_UNIT_LENGTH;
        return descriptor[5] && length >= UAC1_FEATURE_CONTROLS_OFFSET + descriptor[5] + FEATURE_UNIT_TRAILER;   /* bmaControls(0) at least */
    case UAC_MIXER_UNIT:
    case UAC_SELECTOR_UNIT:
        if (length < UNIT_WITH_PINS_LENGTH || descriptor[4] == 0 || length < UNIT_WITH_PINS_LENGTH + descriptor[4]) return 0;
        entity->source = descriptor[5];
        return 1;
    default:
        break;
    }
    if (!two && (subtype == UAC1_PROCESSING_UNIT || subtype == UAC1_EXTENSION_UNIT)) {
        if (length < PROCESSING_UNIT_LENGTH || descriptor[6] == 0) return 0;
        entity->source = descriptor[7];
        return 1;
    }
    if (!two) return 0;
    switch (subtype) {
    case UAC2_PROCESSING_UNIT:
    case UAC2_EXTENSION_UNIT:
        if (length < PROCESSING_UNIT_LENGTH || descriptor[6] == 0) return 0;
        entity->source = descriptor[7];
        return 1;
    case UAC2_EFFECT_UNIT:
        if (length < UAC2_EFFECT_UNIT_LENGTH) return 0;
        entity->source = descriptor[6];
        return 1;
    case UAC2_CLOCK_SOURCE:       return length >= UAC2_CLOCK_SOURCE_LENGTH;
    case UAC2_CLOCK_SELECTOR:
        if (length < UNIT_WITH_PINS_LENGTH || descriptor[4] == 0 || length < UNIT_WITH_PINS_LENGTH + descriptor[4]) return 0;
        entity->source = descriptor[5];
        return 1;
    case UAC2_CLOCK_MULTIPLIER:
        if (length < UNIT_WITH_PINS_LENGTH) return 0;
        entity->source = descriptor[4];
        return 1;
    default:                      return 0;
    }
}

/* Identifier 0 is "none" and a repeated identifier keeps its first entity, like Linux. */
static void entity_add(usb_audio_topology_t *topology, const uint8_t *descriptor) {
    if (topology->entity_count == USB_AUDIO_ENTITY_MAXIMUM) return;
    uint8_t identifier = descriptor[3];
    if (!identifier || topology->entity_index[identifier]) return;
    usb_audio_entity_t *entity = &topology->entities[topology->entity_count];
    *entity = (usb_audio_entity_t){ descriptor, identifier, descriptor[2], 0, 0, 0, 0 };
    if (!entity_fields(entity, descriptor, topology->version)) return;
    topology->entity_index[identifier] = ++topology->entity_count;
}

static void control_interface_parse(usb_audio_topology_t *topology, const usb_descriptor_range_t *range) {
    uint32_t offset = range->start[0];
    const uint8_t *descriptor;
    while ((descriptor = usb_descriptor_next(range, &offset)))
        if (descriptor[1] == DESCRIPTOR_CS_INTERFACE && descriptor[0] >= ENTITY_HEADER_LENGTH && descriptor[2] != AC_HEADER)
            entity_add(topology, descriptor);
}

/* Samples sit in the low bytes of their subslot, so 24-bit audio in 4-byte subslots is S32_LE, like Linux. */
static int sample_format(uint8_t sample_bytes) {
    static const uint32_t formats[] = { SNDRV_PCM_FORMAT_S16_LE, SNDRV_PCM_FORMAT_S24_3LE, SNDRV_PCM_FORMAT_S32_LE };
    for (uint32_t index = 0; index < sizeof(formats) / sizeof(formats[0]); index++)
        if (sound_format_width(formats[index]) / BITS_PER_BYTE == sample_bytes) return (int)formats[index];
    return -1;
}

/* UAC1 Type I: bSamFreqType 0 is a continuous range, otherwise that many discrete rates. */
static uint32_t uac1_rates(const uint8_t *descriptor) {
    uint8_t count = descriptor[7];
    uint32_t needed = UAC1_FORMAT_TYPE_LENGTH + (count ? count : 2u) * SAMPLE_RATE_BYTES;
    if (descriptor[0] < needed) return 0;
    const uint8_t *rates = descriptor + UAC1_FORMAT_TYPE_LENGTH;
    if (!count) return usb_audio_rates_between(read24(rates), read24(rates + SAMPLE_RATE_BYTES), 1);
    uint32_t mask = 0;
    for (uint8_t index = 0; index < count; index++) {
        uint32_t rate = read24(rates + index * SAMPLE_RATE_BYTES);
        mask |= usb_audio_rates_between(rate, rate, 0);
    }
    return mask;
}

/* AS_GENERAL, FORMAT_TYPE and the CS endpoint descriptor; 0 when the alternate carries Type I PCM. */
static int streaming_descriptors_parse(usb_audio_alternate_t *alternate, const usb_descriptor_range_t *range, uint8_t version) {
    int general = 0, format = 0;
    uint32_t offset = range->start[0];
    const uint8_t *descriptor;
    while ((descriptor = usb_descriptor_next(range, &offset))) {
        uint8_t length = descriptor[0];
        if (descriptor[1] == DESCRIPTOR_CS_ENDPOINT && length >= CS_ENDPOINT_LENGTH && descriptor[2] == ENDPOINT_GENERAL && version == 1)
            alternate->sampling_frequency_control = descriptor[3] & UAC1_SAMPLING_FREQUENCY_CONTROL;
        if (descriptor[1] != DESCRIPTOR_CS_INTERFACE || length < SUBTYPE_LENGTH) continue;
        if (descriptor[2] == AS_GENERAL && version == 1 && length >= UAC1_AS_GENERAL_LENGTH) {
            alternate->terminal_link = descriptor[3];
            general = read16(descriptor + 5) == UAC1_FORMAT_PCM;
        } else if (descriptor[2] == AS_GENERAL && version == 2 && length >= UAC2_AS_GENERAL_LENGTH) {
            alternate->terminal_link = descriptor[3];
            alternate->channels = descriptor[10];
            general = descriptor[5] == FORMAT_TYPE_I && (read32(descriptor + 6) & UAC2_FORMAT_PCM);
        } else if (descriptor[2] == AS_FORMAT_TYPE && version == 1 && length >= UAC1_FORMAT_TYPE_LENGTH && descriptor[3] == FORMAT_TYPE_I) {
            alternate->channels = descriptor[4];
            alternate->sample_bytes = descriptor[5];
            alternate->rates = uac1_rates(descriptor);
            format = 1;
        } else if (descriptor[2] == AS_FORMAT_TYPE && version == 2 && length >= UAC2_FORMAT_TYPE_LENGTH && descriptor[3] == FORMAT_TYPE_I) {
            alternate->sample_bytes = descriptor[4];
            format = 1;
        }
    }
    int sample = sample_format(alternate->sample_bytes);
    if (!general || !format || sample < 0 || !alternate->channels) return -1;
    alternate->format = (uint32_t)sample;
    return 0;
}

/* An OUT data endpoint plays (its asynchronous IN partner is the feedback endpoint), an IN one records. */
static int streaming_endpoints_parse(usb_audio_alternate_t *alternate, const usb_descriptor_range_t *range) {
    if (usb_alternate_setting_endpoint(range, USB_TRANSFER_TYPE_ISOCHRONOUS, 0, &alternate->endpoint) == 0) {
        alternate->direction = SOUND_DIRECTION_PLAYBACK;
        int asynchronous = (alternate->endpoint.descriptor.attributes & ENDPOINT_SYNCHRONIZATION_MASK) == ENDPOINT_SYNCHRONIZATION_ASYNC;
        alternate->has_feedback = asynchronous &&
                                  usb_alternate_setting_endpoint(range, USB_TRANSFER_TYPE_ISOCHRONOUS, 1, &alternate->feedback_endpoint) == 0;
        return 0;
    }
    if (usb_alternate_setting_endpoint(range, USB_TRANSFER_TYPE_ISOCHRONOUS, 1, &alternate->endpoint) != 0) return -1;
    alternate->direction = SOUND_DIRECTION_CAPTURE;
    return 0;
}

static void streaming_interface_parse(usb_audio_topology_t *topology, const usb_descriptor_range_t *range) {
    const usb_interface_descriptor_t *interface = (const usb_interface_descriptor_t *)range->start;
    if (interface->interface_class != USB_CLASS_AUDIO || interface->interface_subclass != AUDIO_SUBCLASS_STREAMING
        || interface->alternate_setting == 0 || topology->alternate_count == USB_AUDIO_ALTERNATE_MAXIMUM) return;
    usb_audio_alternate_t *alternate = &topology->alternates[topology->alternate_count];
    *alternate = (usb_audio_alternate_t){ .interface_number = interface->interface_number, .alternate_setting = interface->alternate_setting };
    if (streaming_descriptors_parse(alternate, range, topology->version) != 0 || streaming_endpoints_parse(alternate, range) != 0) return;
    const usb_audio_entity_t *terminal = usb_audio_entity(topology, alternate->terminal_link);
    uint8_t wanted = alternate->direction == SOUND_DIRECTION_PLAYBACK ? UAC_INPUT_TERMINAL : UAC_OUTPUT_TERMINAL;
    if (!terminal || terminal->subtype != wanted) return;
    topology->alternate_count++;
}

int usb_audio_topology_parse(usb_audio_topology_t *topology, const usb_descriptor_range_t *configuration, uint8_t control_interface) {
    for (uint32_t index = 0; index < USB_AUDIO_IDENTIFIER_COUNT; index++) topology->entity_index[index] = 0;
    topology->control_interface = control_interface;
    topology->entity_count = topology->alternate_count = 0;
    topology->version = 0;
    usb_descriptor_range_t range;
    uint32_t offset = 0;
    while (usb_alternate_setting_next(configuration, &offset, &range) == 0) {
        const usb_interface_descriptor_t *interface = (const usb_interface_descriptor_t *)range.start;
        if (interface->interface_number != control_interface || interface->alternate_setting != 0) continue;
        if (interface->interface_class != USB_CLASS_AUDIO || interface->interface_subclass != AUDIO_SUBCLASS_CONTROL) return -1;
        if (interface->interface_protocol == AUDIO_PROTOCOL_VERSION_1) topology->version = 1;
        else if (interface->interface_protocol == AUDIO_PROTOCOL_VERSION_2) topology->version = 2;
        else return -1;
        control_interface_parse(topology, &range);
        break;
    }
    if (!topology->version) return -1;
    offset = 0;
    while (usb_alternate_setting_next(configuration, &offset, &range) == 0) streaming_interface_parse(topology, &range);
    return topology->alternate_count ? 0 : -1;
}
