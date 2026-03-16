#pragma once
/*
 * hal/sound.h — OcarinaOs Audio Hardware Abstraction Layer
 *
 * Same pattern as hal/wifi.h / hal/bluetooth.h / hal/lan.h.
 * Covers output volume, output device selection, and mic input level.
 * Implementation lives in sound.c.
 */

#include <stdint.h>

/* ── Audio device descriptor ────────────────────────────────────────────── */
typedef struct {
    char name[64];      /* friendly name  e.g. "HDA Intel PCH — Speakers" */
    char id[16];        /* short internal id e.g. "hdmi0", "analog0"       */
    int  is_output;     /* 1 = playback device                             */
    int  is_input;      /* 1 = capture / microphone device                 */
    int  is_default;    /* 1 = currently selected as default               */
} sound_dev_t;

/* ── Volume range ───────────────────────────────────────────────────────── */
#define SOUND_VOL_MIN   0
#define SOUND_VOL_MAX   100

/* ── API ─────────────────────────────────────────────────────────────────── */

/*
 * sound_has_adapter()
 *   Returns 1 if an audio adapter was found during sound_init(), 0 otherwise.
 */
int sound_has_adapter(void);

/*
 * sound_init()
 *   Initialise the audio subsystem (probe HDA/AC97/USB-audio controllers).
 *   Returns 0 if at least one device found, -1 if no audio hardware present.
 */
int sound_init(void);

/*
 * sound_enum_outputs(out, max)
 *   Fill `out` with up to `max` playback (output) devices.
 *   Returns the count found, or -1 on error.
 */
int sound_enum_outputs(sound_dev_t *out, int max);

/*
 * sound_enum_inputs(out, max)
 *   Fill `out` with up to `max` capture (input / mic) devices.
 *   Returns the count found, or -1 on error.
 */
int sound_enum_inputs(sound_dev_t *out, int max);

/*
 * sound_set_output(id)
 *   Select the default playback device by its short id.
 *   Returns 0 on success, -1 if id not found.
 */
int sound_set_output(const char *id);

/*
 * sound_set_input(id)
 *   Select the default capture device by its short id.
 *   Returns 0 on success, -1 if id not found.
 */
int sound_set_input(const char *id);

/*
 * sound_set_volume(vol)
 *   Set master output volume.  vol is clamped to [SOUND_VOL_MIN, SOUND_VOL_MAX].
 */
void sound_set_volume(int vol);

/*
 * sound_get_volume()
 *   Returns the current master output volume (0-100).
 */
int sound_get_volume(void);

/*
 * sound_set_mute(muted)
 *   1 = mute output, 0 = unmute.
 */
void sound_set_mute(int muted);

/*
 * sound_get_mute()
 *   Returns 1 if currently muted, 0 if not.
 */
int sound_get_mute(void);

/*
 * sound_set_mic_volume(vol)
 *   Set microphone / capture gain (0-100).
 */
void sound_set_mic_volume(int vol);

/*
 * sound_get_mic_volume()
 *   Returns current mic gain (0-100).
 */
int sound_get_mic_volume(void);

/*
 * sound_test_tone()
 *   Play a short 1 kHz sine-wave beep through the current output device.
 *   Useful so the user can confirm the correct device is selected.
 *   Blocks for ~500 ms.
 */
void sound_test_tone(void);
