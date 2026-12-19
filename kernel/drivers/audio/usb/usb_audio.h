/* kernel/drivers/audio/usb/usb_audio.h — USB Audio Class 1 and 2: topology, mixer and isochronous streams behind one ALSA card (see docs/drivers/audio.md). */
#pragma once
#include "drivers/audio/alsa/sound_card.h"
#include "drivers/usb/stream/usb_stream.h"

#define USB_AUDIO_ENTITY_MAXIMUM     32
#define USB_AUDIO_ALTERNATE_MAXIMUM  16
#define USB_AUDIO_IDENTIFIER_COUNT   256
#define USB_AUDIO_NAME_LENGTH        32
#define USB_AUDIO_LONG_NAME_LENGTH   80
#define USB_AUDIO_REQUEST_BYTES      4096

/* Class-specific AC descriptor subtypes shared by both versions; the rest differ (UAC1 7/8, UAC2 7..12). */
#define UAC_INPUT_TERMINAL           0x02
#define UAC_OUTPUT_TERMINAL          0x03
#define UAC_MIXER_UNIT               0x04
#define UAC_SELECTOR_UNIT            0x05
#define UAC_FEATURE_UNIT             0x06
#define UAC2_CLOCK_SOURCE            0x0A
#define UAC2_CLOCK_SELECTOR          0x0B
#define UAC2_CLOCK_MULTIPLIER        0x0C
#define UAC_TERMINAL_STREAMING       0x0101

/* Requests: bmRequestType class | interface or endpoint, bRequest per version. */
#define UAC_REQUEST_TYPE_INTERFACE   0x21
#define UAC_REQUEST_TYPE_ENDPOINT    0x22
#define UAC_SET_CUR                  0x01
#define UAC1_GET_CUR                 0x81
#define UAC1_GET_MIN                 0x82
#define UAC1_GET_MAX                 0x83
#define UAC1_GET_RES                 0x84
#define UAC2_CUR                     0x01
#define UAC2_RANGE                   0x02

/* A terminal, unit or clock of the Audio Control interface. */
typedef struct {
    const uint8_t *descriptor;      /* inside the device's configuration copy */
    uint8_t  identifier;
    uint8_t  subtype;
    uint16_t terminal_type;         /* terminals only */
    uint8_t  source;                /* first input of units, output terminals and clock selectors/multipliers; 0 when none */
    uint8_t  clock;                 /* UAC2 terminals: bCSourceID */
    uint8_t  channels;              /* input terminals: bNrChannels */
} usb_audio_entity_t;

/* One alternate setting of an Audio Streaming interface that carries Type I PCM. */
typedef struct {
    uint8_t  interface_number;
    uint8_t  alternate_setting;
    uint8_t  direction;             /* SOUND_DIRECTION_*: an OUT data endpoint plays */
    uint8_t  terminal_link;
    uint32_t format;                /* SNDRV_PCM_FORMAT_* */
    uint8_t  channels;
    uint8_t  sample_bytes;          /* bSubframeSize / bSubslotSize */
    uint8_t  sampling_frequency_control;   /* UAC1: the rate is set on the endpoint */
    uint8_t  has_feedback;
    uint32_t rates;                 /* SOUND_RATE_*; UAC2 reads them from the clock source at probe */
    usb_endpoint_t endpoint;
    usb_endpoint_t feedback_endpoint;
} usb_audio_alternate_t;

typedef struct {
    uint8_t  version;               /* 1 or 2, from the AC interface protocol */
    uint8_t  control_interface;
    uint8_t  entity_count;
    uint8_t  alternate_count;
    uint8_t  entity_index[USB_AUDIO_IDENTIFIER_COUNT];   /* identifier -> entity + 1, 0 when absent */
    usb_audio_entity_t entities[USB_AUDIO_ENTITY_MAXIMUM];
    usb_audio_alternate_t alternates[USB_AUDIO_ALTERNATE_MAXIMUM];
} usb_audio_topology_t;

/* A mixer element: one feature unit control applied to the master channel or to every logical channel. */
typedef struct {
    uint8_t  unit;
    uint8_t  selector;              /* control selector: mute or volume */
    uint8_t  first_channel;         /* 0 for the master channel */
    uint8_t  last_channel;
    int16_t  raw_minimum;           /* volume: 1/256 dB */
    int16_t  raw_resolution;
} usb_audio_feature_t;

/* Runtime of one direction: written by the PCM operations under the card lock and by the stream callbacks. */
typedef struct {
    sound_card_t *card;
    uint8_t   direction;
    uint8_t   running;
    uint8_t   feedback_shift_known;
    int8_t    feedback_shift;       /* Linux freqshift: bits the device's feedback value is shifted from 16.16 */
    const usb_audio_alternate_t *alternate;
    usb_stream_t *data;
    usb_stream_t *feedback;
    uint8_t  *ring;
    uint32_t  buffer_frames;
    uint32_t  period_frames;
    uint32_t  frame_bytes;
    uint32_t  rate;
    uint16_t  packet_count;
    uint16_t  intervals_per_packet; /* bus intervals (1 ms frames, 125 us microframes at high speed) per packet */
    uint32_t  nominal_frames;       /* frames per bus interval, 16.16 (Linux freqn) */
    uint32_t  feedback_frames;      /* the device's measured rate in the same unit, 0 until a valid report (Linux freqm) */
    uint32_t  accumulator;          /* fraction of a frame carried to the next packet, 16.16 */
    uint64_t  queued_frames;        /* frames handed to packets since prepare */
    uint64_t  position_frames;      /* frames whose packets completed since prepare */
    uint32_t  period_progress;
    uint16_t  pending_head;
    uint16_t  pending_count;
    uint16_t  pending_frames[USB_STREAM_MAXIMUM_PACKETS];   /* frames of each queued OUT packet, oldest first */
} usb_audio_stream_state_t;

typedef struct {
    sound_card_t card;              /* first: the sound core hands it back */
    usb_device_t *device;
    usb_audio_topology_t topology;
    usb_audio_stream_state_t streams[SOUND_DIRECTION_COUNT];
    usb_audio_feature_t features[SOUND_CONTROL_MAXIMUM];
    uint8_t  *request;              /* USB_AUDIO_REQUEST_BYTES of DMA memory for class requests, used under the card lock */
    uint64_t  request_physical;
    char      name[USB_AUDIO_NAME_LENGTH];
    char      long_name[USB_AUDIO_LONG_NAME_LENGTH];
} usb_audio_t;

/* Parses the AC interface's entities and every Type I PCM alternate setting linked to them; 0, or -1 when nothing streams. */
int  usb_audio_topology_parse(usb_audio_topology_t *topology, const usb_descriptor_range_t *configuration, uint8_t control_interface);
const usb_audio_entity_t *usb_audio_entity(const usb_audio_topology_t *topology, uint8_t identifier);
/* Linux snd_pcm_rate_to_rate_bit over a range: the SOUND_RATE_* bits of the standard rates from minimum to maximum. */
uint32_t usb_audio_rates_between(uint32_t minimum, uint32_t maximum, uint32_t resolution);

/* UAC2: the clock source behind the alternate's terminal, through selectors (first input) and multipliers; NULL if none. */
const usb_audio_entity_t *usb_audio_clock_source(const usb_audio_topology_t *topology, const usb_audio_alternate_t *alternate);
/* Class request with its data stage in audio->request; transferred bytes or -1. */
int  usb_audio_request(usb_audio_t *audio, const usb_control_request_t *request);
/* Feature unit controls along every output terminal's path become card->controls. */
void usb_audio_mixer_create(usb_audio_t *audio);
void usb_audio_control_apply(sound_card_t *card, const sound_control_t *control);

int      usb_audio_stream_supported(sound_card_t *card, int direction, const sound_stream_setup_t *setup);
int      usb_audio_stream_prepare(sound_card_t *card, int direction, const sound_stream_setup_t *setup);
void     usb_audio_stream_start(sound_card_t *card, int direction);
void     usb_audio_stream_stop(sound_card_t *card, int direction);
uint32_t usb_audio_stream_position(sound_card_t *card, int direction);
void     usb_audio_stream_close(sound_card_t *card, int direction);
