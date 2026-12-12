/* hal/audio/sound.h — kernel audio API: devices, volume, mute and a test tone, backed by the HDA driver (see docs/drivers/audio.md). */
#pragma once
#include <stdint.h>

#define SOUND_VOLUME_MINIMUM  0
#define SOUND_VOLUME_MAXIMUM  100

typedef struct {
    char name[64];      /* e.g. "Speaker", "Headphones", "Microphone" */
    char id[16];        /* e.g. "pin3": the codec pin node behind the device */
    int  is_output;
    int  is_input;
    int  is_default;
} sound_device_t;

/* Probes the HDA controller, enables the default output and input and self-tests their DMA. Returns 0 or -1. */
int  sound_initialize(void);
int  sound_has_adapter(void);

/* Fill devices with up to maximum entries and return the count. */
int  sound_enumerate_outputs(sound_device_t *devices, int maximum);
int  sound_enumerate_inputs(sound_device_t *devices, int maximum);

/* Return 0 on success, -1 if no device has this id. */
int  sound_set_output(const char *id);
int  sound_set_input(const char *id);

void sound_set_volume(int volume);
int  sound_get_volume(void);
void sound_set_mute(int muted);
int  sound_get_mute(void);
void sound_set_microphone_volume(int volume);
int  sound_get_microphone_volume(void);

/* Plays a 1 kHz tone for 250 ms on the current output; blocks until the DMA reaches its end. */
void sound_test_tone(void);
