/* kernel/drivers/audio/alsa/sound_format.c — sample formats and rates the sound core knows (Linux SNDRV_PCM_RATE_* order). */
#include "sound_card.h"
#include "alsa_uapi.h"

const uint32_t sound_rate_values[SOUND_RATE_COUNT] = {
    5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200, 96000, 176400, 192000,
};

uint32_t sound_format_width(uint32_t format) {
    switch (format) {
    case SNDRV_PCM_FORMAT_S16_LE:   return 16;
    case SNDRV_PCM_FORMAT_S24_3LE:  return 24;
    case SNDRV_PCM_FORMAT_S32_LE:   return 32;
    default:                        return 0;
    }
}

void sound_capabilities_set_stereo(sound_stream_capabilities_t *capabilities, uint32_t rates) {
    capabilities->rates = rates;
    capabilities->formats = SOUND_FORMAT_BIT(SNDRV_PCM_FORMAT_S16_LE);
    capabilities->channels_minimum = capabilities->channels_maximum = SOUND_CHANNELS;
}
