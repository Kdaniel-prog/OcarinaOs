/* kernel/drivers/audio/usb/usb_audio_mixer.c — USB audio feature units as ALSA mixer elements with dB scales, named like Linux (see docs/drivers/audio.md). */
#include "usb_audio.h"

#define FEATURE_MUTE                 0x01      /* control selectors, the same in UAC1 and UAC2 */
#define FEATURE_VOLUME               0x02
#define UAC1_CONTROLS_OFFSET         6
#define UAC2_CONTROLS_OFFSET         5
#define UAC2_CONTROL_BYTES           4
#define UAC2_CONTROL_BITS            2
#define UAC2_CONTROL_PROGRAMMABLE    0x3
#define FEATURE_TRAILER              1         /* iFeature */
#define VOLUME_BYTES                 2
#define MUTE_BYTES                   1
#define UAC2_RANGE_HEADER            2         /* wNumSubRanges, then (MIN, MAX, RES) */
#define CENTI_DECIBELS_PER_DECIBEL   100
#define RAW_UNITS_PER_DECIBEL        256
#define TERMINAL_TYPE_CLASS_SHIFT    8
#define TERMINAL_INPUT_CLASS         0x02
#define TERMINAL_SPEAKER             0x0301
#define TERMINAL_HEADPHONES          0x0302
#define TERMINAL_DESKTOP_SPEAKER     0x0304
#define TERMINAL_LINE_CONNECTOR      0x0603
#define TERMINAL_SPDIF               0x0605

typedef struct {
    uint8_t unit;
    uint8_t selector;
    uint8_t channel;
} feature_address_t;

/* Linux get_term_name with term_only: what the user sees in the element name. */
static const char *terminal_name(uint16_t terminal_type) {
    switch (terminal_type) {
    case TERMINAL_SPEAKER:
    case TERMINAL_DESKTOP_SPEAKER:  return "Speaker";
    case TERMINAL_HEADPHONES:       return "Headphone";
    case TERMINAL_LINE_CONNECTOR:   return "Line";
    case TERMINAL_SPDIF:            return "IEC958";
    default:                        return (terminal_type >> TERMINAL_TYPE_CLASS_SHIFT) == TERMINAL_INPUT_CLASS ? "Mic" : "PCM";
    }
}

static int request_read(usb_audio_t *audio, const feature_address_t *address, uint8_t request, uint16_t length) {
    usb_control_request_t control = {
        USB_REQUEST_DIRECTION_IN | UAC_REQUEST_TYPE_INTERFACE, request, (uint16_t)(address->selector << 8 | address->channel),
        (uint16_t)(address->unit << 8 | audio->topology.control_interface), length,
    };
    return usb_audio_request(audio, &control) == length ? 0 : -1;
}

static int16_t request_value(const usb_audio_t *audio, uint32_t offset) {
    return (int16_t)(audio->request[offset] | audio->request[offset + 1] << 8);
}

/* UAC1: GET_MIN, GET_MAX, GET_RES; UAC2: one RANGE request with the first subrange. */
static int volume_range(usb_audio_t *audio, const feature_address_t *address, int16_t range[3]) {
    if (audio->topology.version == 2) {
        if (request_read(audio, address, UAC2_RANGE, UAC2_RANGE_HEADER + 3 * VOLUME_BYTES) != 0) return -1;
        for (int index = 0; index < 3; index++) range[index] = request_value(audio, UAC2_RANGE_HEADER + index * VOLUME_BYTES);
        return 0;
    }
    static const uint8_t requests[3] = { UAC1_GET_MIN, UAC1_GET_MAX, UAC1_GET_RES };
    for (int index = 0; index < 3; index++) {
        if (request_read(audio, address, requests[index], VOLUME_BYTES) != 0) return -1;
        range[index] = request_value(audio, 0);
    }
    return 0;
}

static uint8_t current_request(const usb_audio_t *audio) { return audio->topology.version == 2 ? UAC2_CUR : UAC1_GET_CUR; }

static int volume_control_fill(usb_audio_t *audio, const feature_address_t *address, sound_control_t *control, usb_audio_feature_t *feature) {
    int16_t range[3];
    if (volume_range(audio, address, range) != 0 || range[1] <= range[0]) return -1;
    int16_t resolution = range[2] > 0 ? range[2] : 1;
    feature->raw_minimum = range[0];
    feature->raw_resolution = resolution;
    control->maximum = (range[1] - range[0]) / resolution;
    control->decibel_minimum = range[0] * CENTI_DECIBELS_PER_DECIBEL / RAW_UNITS_PER_DECIBEL;
    control->decibel_step = resolution * CENTI_DECIBELS_PER_DECIBEL / RAW_UNITS_PER_DECIBEL;
    if (!control->decibel_step) control->decibel_step = 1;
    int32_t value = request_read(audio, address, current_request(audio), VOLUME_BYTES) == 0
                  ? (request_value(audio, 0) - range[0]) / resolution : control->maximum;
    control->value = value < 0 ? 0 : (value > control->maximum ? control->maximum : value);
    return 0;
}

static void mute_control_fill(usb_audio_t *audio, const feature_address_t *address, sound_control_t *control) {
    control->is_switch = 1;
    control->maximum = 1;
    control->value = request_read(audio, address, current_request(audio), MUTE_BYTES) == 0 ? !audio->request[0] : 1;
}

/* The controls a channel's bmaControls entry offers, as the UAC1 bit for the selector (UAC2 needs both bits: host programmable). */
static int channel_has(const usb_audio_t *audio, const uint8_t *unit, uint8_t channel, uint8_t selector) {
    uint8_t bit = (uint8_t)(selector - 1);
    if (audio->topology.version == 2) {
        const uint8_t *controls = unit + UAC2_CONTROLS_OFFSET + channel * UAC2_CONTROL_BYTES;
        return ((controls[0] >> (bit * UAC2_CONTROL_BITS)) & UAC2_CONTROL_PROGRAMMABLE) == UAC2_CONTROL_PROGRAMMABLE;
    }
    return (unit[UAC1_CONTROLS_OFFSET + channel * unit[5]] >> bit) & 1;
}

static uint8_t unit_channels(const usb_audio_t *audio, const uint8_t *unit) {
    uint32_t entry = audio->topology.version == 2 ? UAC2_CONTROL_BYTES : unit[5];
    uint32_t offset = audio->topology.version == 2 ? UAC2_CONTROLS_OFFSET : UAC1_CONTROLS_OFFSET;
    uint32_t entries = (unit[0] - offset - FEATURE_TRAILER) / entry;
    return entries ? (uint8_t)(entries - 1) : 0;
}

static int control_named(const sound_card_t *card, const char *name) {
    for (int index = 0; index < card->control_count; index++) {
        const char *existing = card->controls[index].name;
        int position = 0;
        while (existing[position] && existing[position] == name[position]) position++;
        if (existing[position] == name[position]) return 1;
    }
    return 0;
}

typedef struct {
    const usb_audio_entity_t *unit;
    const char *prefix;             /* "PCM", "Mic", ... */
    int direction;
} feature_path_t;

static void control_name(sound_control_t *control, const feature_path_t *path, uint8_t selector) {
    text_t text = TEXT_INITIALIZER(control->name);
    text_append(&text, path->prefix);
    text_append(&text, path->direction == SOUND_DIRECTION_CAPTURE ? " Capture" : " Playback");
    text_append(&text, selector == FEATURE_VOLUME ? " Volume" : " Switch");
}

/* One element per control: the master channel when it has the control, otherwise every logical channel together. */
static void feature_control_add(usb_audio_t *audio, const feature_path_t *path, uint8_t selector) {
    sound_card_t *card = &audio->card;
    if (card->control_count == SOUND_CONTROL_MAXIMUM) return;
    const uint8_t *unit = path->unit->descriptor;
    uint8_t channels = unit_channels(audio, unit);
    feature_address_t address = { path->unit->identifier, selector, 0 };
    usb_audio_feature_t *feature = &audio->features[card->control_count];
    *feature = (usb_audio_feature_t){ address.unit, selector, 0, 0, 0, 0 };
    if (!channel_has(audio, unit, 0, selector)) {
        if (!channels || !channel_has(audio, unit, 1, selector)) return;
        address.channel = feature->first_channel = 1;
        feature->last_channel = channels;
    }
    sound_control_t *control = &card->controls[card->control_count];
    *control = (sound_control_t){ .direction = path->direction, .private_value = (uint32_t)card->control_count };
    control_name(control, path, selector);
    if (control_named(card, control->name)) return;
    if (selector == FEATURE_MUTE) mute_control_fill(audio, &address, control);
    else if (volume_control_fill(audio, &address, control, feature) != 0) return;
    card->control_count++;
}

/* Linux parse_audio_unit from each output terminal: the units up to the input terminal name the path's elements. */
static void output_terminal_walk(usb_audio_t *audio, const usb_audio_entity_t *output, uint32_t *seen) {
    const usb_audio_topology_t *topology = &audio->topology;
    const usb_audio_entity_t *features[USB_AUDIO_ENTITY_MAXIMUM];
    uint32_t feature_count = 0;
    const usb_audio_entity_t *entity = usb_audio_entity(topology, output->source);
    for (uint32_t step = 0; entity && entity->subtype != UAC_INPUT_TERMINAL && step < USB_AUDIO_ENTITY_MAXIMUM; step++) {
        uint32_t bit = 1u << (entity - topology->entities);
        if (entity->subtype == UAC_FEATURE_UNIT && !(*seen & bit)) features[feature_count++] = entity;
        *seen |= bit;
        entity = usb_audio_entity(topology, entity->source);
    }
    if (!entity || entity->subtype != UAC_INPUT_TERMINAL) return;
    int capture = output->terminal_type == UAC_TERMINAL_STREAMING;
    for (uint32_t index = 0; index < feature_count; index++) {
        feature_path_t path = { features[index], terminal_name(entity->terminal_type), capture ? SOUND_DIRECTION_CAPTURE : SOUND_DIRECTION_PLAYBACK };
        feature_control_add(audio, &path, FEATURE_VOLUME);
        feature_control_add(audio, &path, FEATURE_MUTE);
    }
}

void usb_audio_mixer_create(usb_audio_t *audio) {
    uint32_t seen = 0;
    for (uint32_t index = 0; index < audio->topology.entity_count; index++)
        if (audio->topology.entities[index].subtype == UAC_OUTPUT_TERMINAL) output_terminal_walk(audio, &audio->topology.entities[index], &seen);
}

void usb_audio_control_apply(sound_card_t *card, const sound_control_t *control) {
    usb_audio_t *audio = (usb_audio_t *)card;
    const usb_audio_feature_t *feature = &audio->features[control->private_value];
    uint16_t length = feature->selector == FEATURE_MUTE ? MUTE_BYTES : VOLUME_BYTES;
    int16_t raw = feature->selector == FEATURE_MUTE ? !control->value
                : (int16_t)(feature->raw_minimum + control->value * feature->raw_resolution);
    for (uint8_t channel = feature->first_channel; channel <= feature->last_channel; channel++) {
        audio->request[0] = (uint8_t)raw;
        audio->request[1] = (uint8_t)((uint16_t)raw >> 8);
        usb_control_request_t request = { UAC_REQUEST_TYPE_INTERFACE, UAC_SET_CUR, (uint16_t)(feature->selector << 8 | channel),
                                          (uint16_t)(feature->unit << 8 | audio->topology.control_interface), length };
        usb_audio_request(audio, &request);
    }
}
