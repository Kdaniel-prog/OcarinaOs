/* kernel/drivers/audio/hda/hda.h — Intel High Definition Audio controller and codec driver (see docs/drivers/audio.md). */
#pragma once

/* Resets the first HDA controller, walks its codec, self-tests both streams and registers it as a /dev/snd card. */
void hda_initialize(void);
