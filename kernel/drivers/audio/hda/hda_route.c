/* kernel/drivers/audio/hda/hda_route.c — HDA jack detection and routes: speaker/headphone automute, microphone switching, volume and mute (see docs/drivers/audio.md). */
#include "hda_internal.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define HDA_SCORE_PLUGGED       64    /* a plugged, detectable jack beats every other input */
#define HDA_SCORE_BUILT_IN      32    /* then a built-in microphone, then jacks without detection */
#define HDA_NODE_BITMAP_WORDS   8     /* 256 node IDs */
#define HDA_PERCENT             100
#define HDA_DEFAULT_PLAYBACK_PERCENT 75
#define HDA_DEFAULT_CAPTURE_PERCENT  50
#define HDA_QUARTER_DECIBEL_TO_CENTIBEL 25

static int hda_direction_of(const hda_path_t *path) {
    return path->is_output ? SOUND_DIRECTION_PLAYBACK : SOUND_DIRECTION_CAPTURE;
}

/* Linux automute and auto-mic order: headphone over line out over speaker; microphone over line in. */
static int hda_path_priority(const hda_path_t *path) {
    switch (path->default_device) {
    case HDA_DEVICE_HEADPHONE:  return 2;
    case HDA_DEVICE_MICROPHONE: return 2;
    case HDA_DEVICE_LINE_OUT:   return 1;
    case HDA_DEVICE_LINE_IN:    return 1;
    default:                    return 0;
    }
}

/* Analog paths first: a codec with both drives its line or headphone jack, not its S/PDIF pin. */
const hda_path_t *hda_preferred_path(const hda_codec_t *codec, int is_output) {
    const hda_path_t *best = NULL;
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        if (path->is_output != is_output) continue;
        if (!best || (best->is_digital && !path->is_digital) ||
            (best->is_digital == path->is_digital && hda_path_priority(path) > hda_path_priority(best))) best = path;
    }
    return best;
}

/* Linux is_jack_detectable: presence detection without the "no presence" override, and unsolicited responses (no jack polling). */
static int hda_jack_detectable(const hda_codec_t *codec, const hda_path_t *path) {
    const hda_widget_t *pin = hda_widget(codec, path->pin_node);
    if (!pin || path->is_digital || path->connectivity == HDA_CONNECTIVITY_FIXED) return 0;
    if (codec->controller->interrupt_mode == PCI_INTERRUPT_NONE) return 0;
    uint32_t miscellaneous = (pin->configuration_default >> HDA_CONFIGURATION_MISCELLANEOUS_SHIFT) & 0xF;
    return (pin->pin_capabilities & HDA_PIN_PRESENCE_DETECT) && (pin->capabilities & HDA_WIDGET_UNSOLICITED_CAPABLE) &&
           !(miscellaneous & HDA_CONFIGURATION_NO_PRESENCE_DETECT);
}

/* All analog paths of a direction are candidates; a codec without analog paths uses its first digital one. */
void hda_routes_classify(hda_codec_t *codec) {
    const hda_path_t *preferred[2] = { hda_preferred_path(codec, 0), hda_preferred_path(codec, 1) };
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        hda_path_t *path = &codec->paths[path_index];
        const hda_path_t *best = preferred[path->is_output];
        path->is_candidate = (uint8_t)(path == best || (!path->is_digital && !best->is_digital));
        path->jack_detectable = (uint8_t)(path->is_candidate && hda_jack_detectable(codec, path));
        path->present = 1;
        path->active = 0;
    }
}

/* A pin has at most one path, so the path index names its jack in unsolicited responses. */
static uint8_t hda_path_tag(const hda_codec_t *codec, const hda_path_t *path) {
    return (uint8_t)(path - codec->paths + 1);
}

void hda_jacks_enable(const hda_codec_t *codec) {
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        if (path->jack_detectable)
            hda_set(codec, path->pin_node, HDA_VERB_SET_UNSOLICITED_ENABLE, (uint8_t)(HDA_UNSOLICITED_ENABLE | hda_path_tag(codec, path)));
    }
}

/* Linux read_pin_sense: pins that need it get a sense trigger first. */
static int hda_pin_present(const hda_codec_t *codec, uint8_t pin_node) {
    const hda_widget_t *pin = hda_widget(codec, pin_node);
    if (pin->pin_capabilities & HDA_PIN_TRIGGER_REQUIRED) hda_set(codec, pin_node, HDA_VERB_SET_PIN_SENSE, 0);
    return (hda_command(codec, pin_node, (uint32_t)HDA_VERB_GET_PIN_SENSE << 8) & HDA_PIN_SENSE_PRESENT) != 0;
}

int hda_jacks_sense(hda_codec_t *codec, uint64_t tags) {
    int changed = 0;
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        hda_path_t *path = &codec->paths[path_index];
        if (!path->jack_detectable || !(tags & (1ull << hda_path_tag(codec, path)))) continue;
        uint8_t present = (uint8_t)hda_pin_present(codec, path->pin_node);
        changed |= present != path->present;
        path->present = present;
    }
    return changed;
}

/* Linux automute: a plugged jack mutes every output of lower priority; undetectable jacks mute nothing. */
static void hda_outputs_choose(hda_codec_t *codec) {
    int plugged_priority = -1;
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        if (path->is_output && path->is_candidate && path->jack_detectable && path->present && hda_path_priority(path) > plugged_priority)
            plugged_priority = hda_path_priority(path);
    }
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        hda_path_t *path = &codec->paths[path_index];
        if (path->is_output && path->is_candidate) path->active = (uint8_t)(hda_path_priority(path) >= plugged_priority);
    }
}

static int hda_input_score(const hda_path_t *path) {
    int base = path->jack_detectable ? (path->present ? HDA_SCORE_PLUGGED : 0)
                                     : (path->connectivity == HDA_CONNECTIVITY_FIXED ? HDA_SCORE_BUILT_IN : 0);
    return base + hda_path_priority(path);
}

/* Linux auto-mic: the plugged jack with the highest priority, else the built-in microphone, else the first input. */
static hda_path_t *hda_input_choose(hda_codec_t *codec) {
    hda_path_t *best = NULL;
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        hda_path_t *path = &codec->paths[path_index];
        if (path->is_output || !path->is_candidate) continue;
        path->active = 0;
        if (!best || hda_input_score(path) > hda_input_score(best)) best = path;
    }
    if (best) best->active = 1;
    return best;
}

static const hda_path_t *hda_active_input(const hda_codec_t *codec) {
    for (int path_index = 0; path_index < codec->path_count; path_index++)
        if (!codec->paths[path_index].is_output && codec->paths[path_index].active) return &codec->paths[path_index];
    return NULL;
}

/* Linux snd_hda_get_default_vref: microphone bias at 80 %, else 50 %, else 100 %. */
static uint8_t hda_microphone_bias(const hda_widget_t *pin) {
    uint32_t bias = (pin->pin_capabilities >> HDA_PIN_VREF_SHIFT) & 0xFF;
    if (bias & HDA_PIN_VREF_80) return HDA_PIN_CONTROL_VREF_80;
    if (bias & HDA_PIN_VREF_50) return HDA_PIN_CONTROL_VREF_50;
    if (bias & HDA_PIN_VREF_100) return HDA_PIN_CONTROL_VREF_100;
    return 0;
}

static uint8_t hda_pin_control(const hda_path_t *path, const hda_widget_t *pin) {
    if (!path->is_output) return (uint8_t)(HDA_PIN_CONTROL_INPUT | (path->default_device == HDA_DEVICE_MICROPHONE ? hda_microphone_bias(pin) : 0));
    return (uint8_t)(HDA_PIN_CONTROL_OUTPUT | (path->default_device == HDA_DEVICE_HEADPHONE ? HDA_PIN_CONTROL_HEADPHONE : 0));
}

static void hda_path_enable(const hda_codec_t *codec, const hda_path_t *path) {
    for (uint8_t position = 0; position < path->node_count; position++) {
        const hda_widget_t *widget = hda_widget(codec, path->nodes[position]);
        if (!widget) continue;
        hda_set(codec, widget->node, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
        if (position + 1 < path->node_count && widget->connection_count > 1 && widget->type != HDA_WIDGET_MIXER)
            hda_set(codec, widget->node, HDA_VERB_SET_CONNECTION_SELECT, path->connection_index[position]);
    }
    const hda_widget_t *pin = hda_widget(codec, path->pin_node);
    if (!pin) return;
    hda_set(codec, pin->node, HDA_VERB_SET_PIN_CONTROL, hda_pin_control(path, pin));
    if (path->is_output && (pin->pin_capabilities & HDA_PIN_EAPD_CAPABLE)) hda_set(codec, pin->node, HDA_VERB_SET_EAPD, HDA_EAPD_ENABLE);
}

/* Linux do_automute: the pin stops driving and its external amplifier (EAPD) turns off. */
static void hda_output_mute(const hda_codec_t *codec, const hda_path_t *path) {
    const hda_widget_t *pin = hda_widget(codec, path->pin_node);
    if (!pin) return;
    hda_set(codec, pin->node, HDA_VERB_SET_PIN_CONTROL, 0);
    if (pin->pin_capabilities & HDA_PIN_EAPD_CAPABLE) hda_set(codec, pin->node, HDA_VERB_SET_EAPD, 0);
}

static void hda_converter_set(const hda_codec_t *codec, uint8_t converter, uint8_t tag, uint16_t format) {
    if (format) hda_set_wide(codec, converter, HDA_VERB_SET_CONVERTER_FORMAT, format);
    hda_set(codec, converter, HDA_VERB_SET_STREAM_CHANNEL, (uint8_t)(tag << 4));
}

/* Playback feeds every candidate DAC (Linux multi-out); capture takes the active input's ADC only. */
void hda_converters_bind(hda_codec_t *codec, int direction, uint16_t format) {
    hda_stream_t *stream = &codec->streams[direction];
    uint8_t tag = format ? stream->tag : 0;
    stream->format = format;
    if (direction == SOUND_DIRECTION_CAPTURE) {
        const hda_path_t *input = hda_active_input(codec);
        if (stream->capture_converter) hda_converter_set(codec, stream->capture_converter, 0, 0);
        stream->capture_converter = format && input ? input->converter_node : 0;
        if (stream->capture_converter) hda_converter_set(codec, stream->capture_converter, tag, format);
        return;
    }
    uint32_t bound[HDA_NODE_BITMAP_WORDS] = { 0 };
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        uint8_t converter = path->converter_node;
        if (!path->is_output || !path->is_candidate || (bound[converter / 32] & (1u << (converter % 32)))) continue;
        bound[converter / 32] |= 1u << (converter % 32);
        hda_converter_set(codec, converter, tag, format);
    }
}

static void hda_set_amplifier(const hda_codec_t *codec, uint8_t node, uint32_t payload) {
    hda_set_wide(codec, node, HDA_VERB_SET_AMPLIFIER, (uint16_t)(payload | HDA_AMPLIFIER_SET_BOTH_CHANNELS));
}

static uint32_t hda_amplifier_payload(uint32_t direction, uint8_t index, uint32_t gain, int muted) {
    return direction | ((uint32_t)index << HDA_AMPLIFIER_INDEX_SHIFT) | (muted ? HDA_AMPLIFIER_MUTE : 0) | (gain & HDA_AMPLIFIER_GAIN_MASK);
}

/* The amplifier closest to the converter carries the volume: DAC output amp for playback, ADC input amp for capture. */
static const hda_widget_t *hda_path_volume_widget(const hda_codec_t *codec, const hda_path_t *path) {
    for (uint8_t step = 0; step < path->node_count; step++) {
        uint8_t position = path->is_output ? (uint8_t)(path->node_count - 1 - step) : step;
        const hda_widget_t *widget = hda_widget(codec, path->nodes[position]);
        if (widget && (widget->capabilities & (path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER))) return widget;
    }
    return NULL;
}

static uint32_t hda_volume_amplifier(const hda_path_t *path, const hda_widget_t *widget) {
    return path->is_output ? widget->output_amplifier : widget->input_amplifier;
}

/* Puts gain_step and the mute on the volume amplifier; every other amplifier on the path sits at 0 dB, unmuted. */
static void hda_path_set_volume(const hda_codec_t *codec, const hda_path_t *path, uint32_t gain_step, int muted) {
    const hda_widget_t *volume_widget = hda_path_volume_widget(codec, path);
    uint32_t volume_capability = path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER;
    uint32_t volume_direction = path->is_output ? HDA_AMPLIFIER_SET_OUTPUT : HDA_AMPLIFIER_SET_INPUT;
    for (uint8_t position = 0; position < path->node_count; position++) {
        const hda_widget_t *widget = hda_widget(codec, path->nodes[position]);
        if (!widget) continue;
        int has_next = position + 1 < path->node_count;
        uint8_t index = (path->is_output || !has_next) ? 0 : path->connection_index[position];
        int is_volume = widget == volume_widget;
        uint32_t gain = is_volume ? gain_step : hda_volume_amplifier(path, widget) & HDA_AMPLIFIER_GAIN_MASK;
        if (widget->capabilities & volume_capability)
            hda_set_amplifier(codec, widget->node, hda_amplifier_payload(volume_direction, index, gain, is_volume && muted));
        if (path->is_output && has_next && (widget->capabilities & HDA_WIDGET_INPUT_AMPLIFIER))
            hda_set_amplifier(codec, widget->node, hda_amplifier_payload(HDA_AMPLIFIER_SET_INPUT, path->connection_index[position],
                                                                         widget->input_amplifier & HDA_AMPLIFIER_GAIN_MASK, 0));
        if (!path->is_output && (widget->capabilities & HDA_WIDGET_OUTPUT_AMPLIFIER))
            hda_set_amplifier(codec, widget->node, hda_amplifier_payload(HDA_AMPLIFIER_SET_OUTPUT, 0, widget->output_amplifier & HDA_AMPLIFIER_GAIN_MASK, 0));
    }
}

static uint32_t hda_amplifier_steps(const hda_codec_t *codec, const hda_path_t *path) {
    const hda_widget_t *widget = hda_path_volume_widget(codec, path);
    return widget ? (hda_volume_amplifier(path, widget) >> HDA_AMPLIFIER_STEPS_SHIFT) & HDA_AMPLIFIER_GAIN_MASK : 0;
}

/* The volume control has the preferred path's step count; other paths get the same fraction of their own range. */
static void hda_volume_apply(const hda_codec_t *codec, int direction) {
    const sound_card_t *card = &codec->card;
    int32_t value = 0, maximum = 0;
    int enabled = 1;
    for (int index = 0; index < card->control_count; index++) {
        const sound_control_t *control = &card->controls[index];
        if (control->is_jack || control->direction != direction) continue;
        if (control->is_switch) enabled = control->value;
        else { value = control->value; maximum = control->maximum; }
    }
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        if (!path->is_candidate || hda_direction_of(path) != direction || (!path->is_output && !path->active)) continue;
        uint32_t steps = hda_amplifier_steps(codec, path);
        uint32_t gain = maximum ? ((uint32_t)value * steps + (uint32_t)maximum / 2) / (uint32_t)maximum : 0;
        hda_path_set_volume(codec, path, gain, !enabled);
    }
}

void hda_control_apply(sound_card_t *card, const sound_control_t *control) {
    if (!control->is_jack) hda_volume_apply(card->driver_data, control->direction);
}

/* Muted outputs first, so a selector shared with an active output ends up on the active one. */
void hda_routes_apply(hda_codec_t *codec) {
    hda_outputs_choose(codec);
    for (int pass = 0; pass < 2; pass++) {
        for (int path_index = 0; path_index < codec->path_count; path_index++) {
            const hda_path_t *path = &codec->paths[path_index];
            if (!path->is_output || !path->is_candidate || path->active != pass) continue;
            if (path->active) hda_path_enable(codec, path);
            else hda_output_mute(codec, path);
        }
    }
    const hda_path_t *input = hda_input_choose(codec);
    if (input) hda_path_enable(codec, input);
    const hda_stream_t *capture = &codec->streams[SOUND_DIRECTION_CAPTURE];
    if (input && capture->format && capture->capture_converter != input->converter_node)
        hda_converters_bind(codec, SOUND_DIRECTION_CAPTURE, capture->format);
    hda_volume_apply(codec, SOUND_DIRECTION_PLAYBACK);
    hda_volume_apply(codec, SOUND_DIRECTION_CAPTURE);
}

/* ── Controls ─────────────────────────────────────────────────────────── */

static int hda_control_exists(const sound_card_t *card, const char *name) {
    for (int index = 0; index < card->control_count; index++) {
        const char *existing = card->controls[index].name, *wanted = name;
        while (*existing && *existing == *wanted) { existing++; wanted++; }
        if (*existing == *wanted) return 1;
    }
    return 0;
}

static void hda_control_add(hda_codec_t *codec, const char *name, sound_control_t description) {
    sound_card_t *card = &codec->card;
    if (card->control_count == SOUND_CONTROL_MAXIMUM || hda_control_exists(card, name)) return;
    int length = 0;
    while (length < (int)sizeof(description.name) - 1 && name[length]) { description.name[length] = name[length]; length++; }
    description.name[length] = '\0';
    card->controls[card->control_count++] = description;
}

/* Volume in amplifier steps with the codec's dB scale (Linux HDA_COMPOSE_AMP_VAL style), plus an on/off switch. */
static void hda_volume_controls_add(hda_codec_t *codec, const hda_path_t *path) {
    int direction = hda_direction_of(path);
    int default_percent = path->is_output ? HDA_DEFAULT_PLAYBACK_PERCENT : HDA_DEFAULT_CAPTURE_PERCENT;
    const hda_widget_t *widget = hda_path_volume_widget(codec, path);
    if (widget) {
        uint32_t amplifier = hda_volume_amplifier(path, widget);
        int32_t offset = (int32_t)(amplifier & HDA_AMPLIFIER_GAIN_MASK);
        int32_t steps = (int32_t)((amplifier >> HDA_AMPLIFIER_STEPS_SHIFT) & HDA_AMPLIFIER_GAIN_MASK);
        int32_t step_size = (int32_t)(((amplifier >> HDA_AMPLIFIER_STEP_SIZE_SHIFT) & HDA_AMPLIFIER_GAIN_MASK) + 1) * HDA_QUARTER_DECIBEL_TO_CENTIBEL;
        sound_control_t volume = { .direction = direction, .maximum = steps, .value = steps * default_percent / HDA_PERCENT,
                                   .decibel_minimum = -offset * step_size, .decibel_step = step_size };
        if (steps) hda_control_add(codec, path->is_output ? "Master Playback Volume" : "Capture Volume", volume);
    }
    sound_control_t enable = { .direction = direction, .is_switch = 1, .maximum = 1, .value = 1 };
    hda_control_add(codec, path->is_output ? "Master Playback Switch" : "Capture Switch", enable);
}

/* Linux snd_hda_jack_add_kctls names: "Headphone Jack", "Front Mic Jack", ... */
static const char *hda_jack_name(const hda_codec_t *codec, const hda_path_t *path) {
    const hda_widget_t *pin = hda_widget(codec, path->pin_node);
    int front = ((pin->configuration_default >> HDA_CONFIGURATION_LOCATION_SHIFT) & HDA_CONFIGURATION_LOCATION_MASK) == HDA_LOCATION_FRONT;
    switch (path->default_device) {
    case HDA_DEVICE_HEADPHONE:  return front ? "Front Headphone Jack" : "Headphone Jack";
    case HDA_DEVICE_MICROPHONE: return front ? "Front Mic Jack" : "Mic Jack";
    case HDA_DEVICE_LINE_OUT:   return "Line Out Jack";
    case HDA_DEVICE_LINE_IN:    return "Line Jack";
    case HDA_DEVICE_SPEAKER:    return "Speaker Jack";
    default:                    return NULL;
    }
}

void hda_controls_add(hda_codec_t *codec) {
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        const hda_path_t *path = hda_preferred_path(codec, direction == SOUND_DIRECTION_PLAYBACK);
        if (path && codec->card.has_direction[direction]) hda_volume_controls_add(codec, path);
    }
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        const char *name = path->jack_detectable ? hda_jack_name(codec, path) : NULL;
        sound_control_t jack = { .direction = hda_direction_of(path), .is_switch = 1, .is_jack = 1, .maximum = 1,
                                 .value = path->present, .private_value = (uint32_t)path_index };
        if (name) hda_control_add(codec, name, jack);
    }
}

void hda_jack_controls_update(hda_codec_t *codec) {
    for (int index = 0; index < codec->card.control_count; index++) {
        sound_control_t *control = &codec->card.controls[index];
        if (control->is_jack) control->value = codec->paths[control->private_value].present;
    }
}

static const char *hda_device_name(uint8_t device) {
    switch (device) {
    case HDA_DEVICE_LINE_OUT:   return "line out";
    case HDA_DEVICE_SPEAKER:    return "speaker";
    case HDA_DEVICE_HEADPHONE:  return "headphone";
    case HDA_DEVICE_LINE_IN:    return "line in";
    case HDA_DEVICE_MICROPHONE: return "microphone";
    default:                    return "other";
    }
}

/* One line per route change, such as "[HDA] codec 0 route: playback headphone 0x21, capture microphone 0x19". */
void hda_route_log(const hda_codec_t *codec) {
    serial_puts("[HDA] codec ");
    serial_put_decimal(codec->address);
    serial_puts(" route:");
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        serial_puts(direction == SOUND_DIRECTION_PLAYBACK ? " playback" : ", capture");
        for (int path_index = 0; path_index < codec->path_count; path_index++) {
            const hda_path_t *path = &codec->paths[path_index];
            if (!path->active || hda_direction_of(path) != direction) continue;
            serial_puts(" ");
            serial_puts(path->is_digital ? "digital" : hda_device_name(path->default_device));
            serial_puts(" 0x");
            serial_put_hex(path->pin_node, 2);
        }
    }
    serial_puts("\n");
}
