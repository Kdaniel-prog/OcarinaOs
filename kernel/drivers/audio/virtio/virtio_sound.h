/* kernel/drivers/audio/virtio/virtio_sound.h — virtio-snd driver (see docs/drivers/audio.md). */
#pragma once

/* Sets up the first virtio-snd device and registers its first output and input PCM stream as a /dev/snd card. */
void virtio_sound_initialize(void);
