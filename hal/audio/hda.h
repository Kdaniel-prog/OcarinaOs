/* hal/audio/hda.h — Intel High Definition Audio controller and codec driver (see docs/drivers/audio.md). */
#pragma once
#include <stdint.h>

#define HDA_PATH_MAXIMUM_NODES 6

/* Default device field of a pin's configuration default (HDA specification 7.3.3.31). */
#define HDA_DEVICE_LINE_OUT    0x0
#define HDA_DEVICE_SPEAKER     0x1
#define HDA_DEVICE_HEADPHONE   0x2
#define HDA_DEVICE_LINE_IN     0x8
#define HDA_DEVICE_MICROPHONE  0xA

/* A widget chain from a converter to a pin: output paths run pin -> ... -> DAC, input paths ADC -> ... -> pin. */
typedef struct {
    int     is_output;
    uint8_t pin_node;
    uint8_t converter_node;
    uint8_t default_device;
    uint8_t node_count;
    uint8_t nodes[HDA_PATH_MAXIMUM_NODES];
    uint8_t connection_index[HDA_PATH_MAXIMUM_NODES];   /* connection taken from nodes[i] to nodes[i + 1] */
} hda_path_t;

/* Resets the first HDA controller, finds the audio codec and discovers its output and input paths. */
int hda_initialize(void);
int hda_path_count(void);
const hda_path_t *hda_path_at(int index);

/* Enables or disables the pin, selects the path's connections and powers its widgets. */
void hda_path_enable(const hda_path_t *path, int enabled);
void hda_path_set_volume(const hda_path_t *path, int volume_percent, int muted);

/* Each direction owns one stream: 48 kHz, 16-bit, stereo samples in a DMA buffer. */
int16_t *hda_stream_buffer(int is_output, uint32_t *byte_count);
int  hda_stream_start(const hda_path_t *path);
void hda_stream_stop(const hda_path_t *path);
int  hda_stream_wait_for_position(const hda_path_t *path, uint32_t minimum_position, uint32_t timeout_microseconds);

/* Runs the path's stream on silence and logs whether the DMA position register advances. */
void hda_stream_self_test(const hda_path_t *path);
