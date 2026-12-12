/* hal/audio/sound.c — kernel audio API on top of the HDA paths: device naming, volume state, test tone. */
#include "sound.h"
#include "hda.h"
#include "platform/serial.h"
#include <stddef.h>

#define SOUND_DEFAULT_VOLUME             75
#define SOUND_DEFAULT_MICROPHONE_VOLUME  50
#define SOUND_SAMPLE_RATE                48000
#define SOUND_CHANNELS                   2
#define SOUND_TONE_FREQUENCY             1000
#define SOUND_TONE_MILLISECONDS          250
#define SOUND_TONE_AMPLITUDE             8000
#define SOUND_HALF_DEGREES_PER_TURN      720
#define SOUND_HALF_DEGREES_PER_HALF_TURN 360
#define SOUND_BHASKARA_DENOMINATOR       162000      /* 4 * 40500: the degree formula rescaled to half-degrees */
#define SOUND_TONE_TIMEOUT_MICROSECONDS  2000000

static int sound_adapter_present = 0;
static int sound_volume = SOUND_DEFAULT_VOLUME;
static int sound_muted = 0;
static int sound_microphone_volume = SOUND_DEFAULT_MICROPHONE_VOLUME;
static const hda_path_t *sound_output = NULL;
static const hda_path_t *sound_input = NULL;

static int sound_clamp_volume(int volume) {
    return volume < SOUND_VOLUME_MINIMUM ? SOUND_VOLUME_MINIMUM : volume > SOUND_VOLUME_MAXIMUM ? SOUND_VOLUME_MAXIMUM : volume;
}

static void sound_copy_text(char *destination, const char *source, int capacity) {
    int length = 0;
    while (length < capacity - 1 && source[length]) { destination[length] = source[length]; length++; }
    destination[length] = '\0';
}

static int sound_text_equal(const char *first, const char *second) {
    while (*first && *first == *second) { first++; second++; }
    return *first == *second;
}

static const char *sound_device_name(const hda_path_t *path) {
    switch (path->default_device) {
    case HDA_DEVICE_LINE_OUT:   return "Line Out";
    case HDA_DEVICE_SPEAKER:    return "Speaker";
    case HDA_DEVICE_HEADPHONE:  return "Headphones";
    case HDA_DEVICE_LINE_IN:    return "Line In";
    case HDA_DEVICE_MICROPHONE: return "Microphone";
    default:                    return path->is_output ? "Audio Output" : "Audio Input";
    }
}

/* Device ids are "pin" followed by the codec pin node number. */
static void sound_device_id(const hda_path_t *path, char *id) {
    char digits[3];
    int digit_count = 0;
    uint8_t node = path->pin_node;
    do { digits[digit_count++] = (char)('0' + node % 10); node /= 10; } while (node);
    sound_copy_text(id, "pin", 4);
    int length = 3;
    while (digit_count) id[length++] = digits[--digit_count];
    id[length] = '\0';
}

static int sound_enumerate(int is_output, sound_device_t *devices, int maximum) {
    int found = 0;
    for (int path_index = 0; path_index < hda_path_count() && found < maximum; path_index++) {
        const hda_path_t *path = hda_path_at(path_index);
        if (path->is_output != is_output) continue;
        sound_device_t *device = &devices[found++];
        sound_copy_text(device->name, sound_device_name(path), sizeof(device->name));
        sound_device_id(path, device->id);
        device->is_output = is_output;
        device->is_input = !is_output;
        device->is_default = path == (is_output ? sound_output : sound_input);
    }
    return found;
}

static const hda_path_t *sound_find_path(int is_output, const char *id) {
    char path_id[16];
    for (int path_index = 0; path_index < hda_path_count(); path_index++) {
        const hda_path_t *path = hda_path_at(path_index);
        sound_device_id(path, path_id);
        if (path->is_output == is_output && sound_text_equal(path_id, id)) return path;
    }
    return NULL;
}

static void sound_apply_volume(void) {
    if (sound_output) hda_path_set_volume(sound_output, sound_volume, sound_muted);
    if (sound_input) hda_path_set_volume(sound_input, sound_microphone_volume, 0);
}

/* Switches the active path of one direction: the old pin is disabled, the new one enabled at the current volume. */
static int sound_select(int is_output, const char *id) {
    const hda_path_t *path = sound_find_path(is_output, id);
    if (!path) return -1;
    const hda_path_t **current = is_output ? &sound_output : &sound_input;
    if (*current) hda_path_enable(*current, 0);
    *current = path;
    hda_path_enable(path, 1);
    sound_apply_volume();
    return 0;
}

static const hda_path_t *sound_first_path(int is_output) {
    for (int path_index = 0; path_index < hda_path_count(); path_index++)
        if (hda_path_at(path_index)->is_output == is_output) return hda_path_at(path_index);
    return NULL;
}

int sound_initialize(void) {
    sound_adapter_present = hda_initialize();
    if (!sound_adapter_present) return -1;
    sound_output = sound_first_path(1);
    sound_input = sound_first_path(0);
    if (sound_output) hda_path_enable(sound_output, 1);
    if (sound_input) hda_path_enable(sound_input, 1);
    sound_apply_volume();
    if (sound_output) hda_stream_self_test(sound_output);
    if (sound_input) hda_stream_self_test(sound_input);
    return 0;
}

int sound_has_adapter(void) { return sound_adapter_present; }

int sound_enumerate_outputs(sound_device_t *devices, int maximum) { return sound_enumerate(1, devices, maximum); }

int sound_enumerate_inputs(sound_device_t *devices, int maximum) { return sound_enumerate(0, devices, maximum); }

int sound_set_output(const char *id) { return sound_select(1, id); }

int sound_set_input(const char *id) { return sound_select(0, id); }

void sound_set_volume(int volume) {
    sound_volume = sound_clamp_volume(volume);
    sound_apply_volume();
}

int sound_get_volume(void) { return sound_volume; }

void sound_set_mute(int muted) {
    sound_muted = muted ? 1 : 0;
    sound_apply_volume();
}

int sound_get_mute(void) { return sound_muted; }

void sound_set_microphone_volume(int volume) {
    sound_microphone_volume = sound_clamp_volume(volume);
    sound_apply_volume();
}

int sound_get_microphone_volume(void) { return sound_microphone_volume; }

/* Bhaskara I sine approximation in integer arithmetic, because the kernel is built without floating point. */
static int16_t sound_sine(uint32_t half_degrees) {
    int sign = 1;
    half_degrees %= SOUND_HALF_DEGREES_PER_TURN;
    if (half_degrees >= SOUND_HALF_DEGREES_PER_HALF_TURN) {
        half_degrees -= SOUND_HALF_DEGREES_PER_HALF_TURN;
        sign = -1;
    }
    int32_t product = (int32_t)(half_degrees * (SOUND_HALF_DEGREES_PER_HALF_TURN - half_degrees));
    return (int16_t)(sign * (4 * product * SOUND_TONE_AMPLITUDE / (SOUND_BHASKARA_DENOMINATOR - product)));
}

void sound_test_tone(void) {
    uint32_t byte_count;
    int16_t *samples = sound_output ? hda_stream_buffer(1, &byte_count) : NULL;
    if (!samples) return;
    uint32_t frame_count = byte_count / (SOUND_CHANNELS * sizeof(int16_t));
    uint32_t tone_frames = SOUND_SAMPLE_RATE / 1000 * SOUND_TONE_MILLISECONDS;
    uint32_t half_degrees_per_frame = SOUND_HALF_DEGREES_PER_TURN * SOUND_TONE_FREQUENCY / SOUND_SAMPLE_RATE;
    for (uint32_t frame = 0; frame < frame_count; frame++) {
        int16_t value = frame < tone_frames ? sound_sine(frame * half_degrees_per_frame) : 0;
        samples[frame * SOUND_CHANNELS] = value;
        samples[frame * SOUND_CHANNELS + 1] = value;
    }
    if (hda_stream_start(sound_output))
        hda_stream_wait_for_position(sound_output, tone_frames * SOUND_CHANNELS * sizeof(int16_t), SOUND_TONE_TIMEOUT_MICROSECONDS);
    hda_stream_stop(sound_output);
}
