/* kernel/drivers/audio/hda/hda_internal.h — Intel HDA types and codec verbs shared by hda.c and hda_route.c (see docs/drivers/audio.md). */
#pragma once
#include <stdint.h>
#include "drivers/audio/alsa/sound_card.h"
#include "hal/bus/pci.h"

#define HDA_VERB_GET_PARAMETER            0xF00
#define HDA_VERB_GET_CONNECTION_ENTRY     0xF02
#define HDA_VERB_GET_PIN_SENSE            0xF09
#define HDA_VERB_GET_CONFIGURATION_DEFAULT 0xF1C
#define HDA_VERB_SET_CONNECTION_SELECT    0x701
#define HDA_VERB_SET_POWER_STATE          0x705
#define HDA_VERB_SET_STREAM_CHANNEL       0x706
#define HDA_VERB_SET_PIN_CONTROL          0x707
#define HDA_VERB_SET_UNSOLICITED_ENABLE   0x708
#define HDA_VERB_SET_PIN_SENSE            0x709
#define HDA_VERB_SET_EAPD                 0x70C
#define HDA_VERB_SET_CONVERTER_FORMAT     0x2
#define HDA_VERB_SET_AMPLIFIER            0x3

#define HDA_PARAMETER_VENDOR_ID           0x00
#define HDA_PARAMETER_NODE_COUNT          0x04
#define HDA_PARAMETER_FUNCTION_TYPE       0x05
#define HDA_PARAMETER_WIDGET_CAPABILITIES 0x09
#define HDA_PARAMETER_PIN_CAPABILITIES    0x0C
#define HDA_PARAMETER_INPUT_AMPLIFIER     0x0D
#define HDA_PARAMETER_CONNECTION_LENGTH   0x0E
#define HDA_PARAMETER_OUTPUT_AMPLIFIER    0x12

#define HDA_WIDGET_OUTPUT                 0x0
#define HDA_WIDGET_INPUT                  0x1
#define HDA_WIDGET_MIXER                  0x2
#define HDA_WIDGET_SELECTOR               0x3
#define HDA_WIDGET_PIN                    0x4
#define HDA_WIDGET_INPUT_AMPLIFIER        (1u << 1)
#define HDA_WIDGET_OUTPUT_AMPLIFIER       (1u << 2)
#define HDA_WIDGET_UNSOLICITED_CAPABLE    (1u << 7)
#define HDA_PIN_TRIGGER_REQUIRED          (1u << 1)
#define HDA_PIN_PRESENCE_DETECT           (1u << 2)
#define HDA_PIN_EAPD_CAPABLE              (1u << 16)
#define HDA_PIN_VREF_SHIFT                8
#define HDA_PIN_VREF_50                   (1u << 1)   /* pin capability VREF bits, after the shift */
#define HDA_PIN_VREF_80                   (1u << 4)
#define HDA_PIN_VREF_100                  (1u << 5)
#define HDA_PIN_CONTROL_VREF_50           0x01
#define HDA_PIN_CONTROL_VREF_80           0x04
#define HDA_PIN_CONTROL_VREF_100          0x05
#define HDA_PIN_CONTROL_INPUT             0x20
#define HDA_PIN_CONTROL_OUTPUT            0x40
#define HDA_PIN_CONTROL_HEADPHONE         0x80
#define HDA_PIN_SENSE_PRESENT             (1u << 31)
#define HDA_UNSOLICITED_ENABLE            0x80
#define HDA_UNSOLICITED_TAG_SHIFT         26      /* a response's bits 31:26 carry the tag set by SET_UNSOLICITED_ENABLE */
#define HDA_EAPD_ENABLE                   0x02
#define HDA_POWER_STATE_D0                0x00
#define HDA_POWER_STATE_D3                0x03

#define HDA_CONFIGURATION_CONNECTIVITY_SHIFT 30
#define HDA_CONNECTIVITY_JACK             0x0
#define HDA_CONNECTIVITY_NONE             0x1
#define HDA_CONNECTIVITY_FIXED            0x2
#define HDA_CONFIGURATION_DEVICE_SHIFT    20
#define HDA_CONFIGURATION_DEVICE_MASK     0xF
#define HDA_CONFIGURATION_MISCELLANEOUS_SHIFT 8
#define HDA_CONFIGURATION_NO_PRESENCE_DETECT  0x1  /* misc bit 0: the jack has no working presence detection */
#define HDA_CONFIGURATION_LOCATION_SHIFT  24
#define HDA_CONFIGURATION_LOCATION_MASK   0xF
#define HDA_LOCATION_FRONT                0x2

/* Default device field of a pin's configuration default (HDA specification 7.3.3.31). */
#define HDA_DEVICE_LINE_OUT               0x0
#define HDA_DEVICE_SPEAKER                0x1
#define HDA_DEVICE_HEADPHONE              0x2
#define HDA_DEVICE_CD                     0x3
#define HDA_DEVICE_LINE_IN                0x8
#define HDA_DEVICE_MICROPHONE             0xA
#define HDA_DEVICE_DIGITAL_OTHER_IN       0xD

#define HDA_AMPLIFIER_SET_OUTPUT          (1u << 15)
#define HDA_AMPLIFIER_SET_INPUT           (1u << 14)
#define HDA_AMPLIFIER_SET_BOTH_CHANNELS   (3u << 12)
#define HDA_AMPLIFIER_INDEX_SHIFT         8
#define HDA_AMPLIFIER_MUTE                (1u << 7)
#define HDA_AMPLIFIER_GAIN_MASK           0x7F
#define HDA_AMPLIFIER_STEPS_SHIFT         8
#define HDA_AMPLIFIER_STEP_SIZE_SHIFT     16

#define HDA_CONNECTION_MAXIMUM            16
#define HDA_PATH_MAXIMUM                  16
#define HDA_PATH_MAXIMUM_NODES            6
#define HDA_CODEC_MAXIMUM                 15    /* STATESTS has one bit per SDIN line */

/* A widget chain from a converter to a pin: output paths run pin -> ... -> DAC, input paths ADC -> ... -> pin. */
typedef struct {
    int     is_output;
    uint8_t pin_node;
    uint8_t converter_node;
    uint8_t default_device;
    uint8_t connectivity;   /* HDA_CONNECTIVITY_JACK or HDA_CONNECTIVITY_FIXED (a built-in speaker or microphone) */
    uint8_t is_digital;     /* the pin is HDMI, DisplayPort or S/PDIF */
    uint8_t node_count;
    uint8_t nodes[HDA_PATH_MAXIMUM_NODES];
    uint8_t connection_index[HDA_PATH_MAXIMUM_NODES];   /* connection taken from nodes[i] to nodes[i + 1] */
    uint8_t is_candidate;   /* the card's stream in this direction may use the path (see hda_route.c) */
    uint8_t jack_detectable;
    uint8_t present;        /* last pin sense; 1 for paths without jack detection */
    uint8_t active;         /* the route currently drives this pin */
} hda_path_t;

typedef struct {
    uint8_t  node;
    uint8_t  type;
    uint8_t  connection_count;
    uint8_t  connections[HDA_CONNECTION_MAXIMUM];
    uint32_t capabilities;
    uint32_t pin_capabilities;
    uint32_t configuration_default;
    uint32_t input_amplifier;
    uint32_t output_amplifier;
} hda_widget_t;

typedef struct {
    volatile uint8_t *registers;
    dma_buffer_t      descriptor_list;
    uint8_t           tag;
    uint8_t           interrupt_bit;      /* SIE/SIS bit: input streams first, then output streams */
    uint16_t          format;             /* SDnFMT of the prepared stream; 0 while no converter is bound */
    uint8_t           capture_converter;  /* the ADC bound to the capture stream, 0 for none */
    uint32_t          buffer_bytes;
    uint8_t           prepared, running;  /* what a resume sets up and starts again */
    sound_stream_setup_t setup;           /* the prepared geometry */
} hda_stream_t;

typedef struct hda_controller hda_controller_t;

/* One codec's audio function group, the paths found in it, and the sound card built on them. */
typedef struct {
    sound_card_t      card;
    hda_controller_t *controller;
    uint8_t           address;
    uint8_t           function_group;
    uint8_t           first_widget_node;
    uint8_t           widget_count;
    uint8_t           registered;         /* the card is in /dev/snd */
    uint8_t           lost;               /* the codec did not answer after a controller reset; its card refuses streams */
    int               digital_only;       /* every output path ends at an HDMI, DisplayPort or S/PDIF pin */
    hda_widget_t     *widgets;
    hda_path_t        paths[HDA_PATH_MAXIMUM];
    int               path_count;
    hda_stream_t      streams[SOUND_DIRECTION_COUNT];
    uint64_t          unsolicited_tags;   /* tags of unsolicited responses not yet handled, under the controller lock */
} hda_codec_t;

struct hda_controller {
    volatile uint8_t    *registers;
    uint64_t             dma_limit;       /* DMA_LIMIT_64_BIT with GCAP.64OK, else DMA_LIMIT_32_BIT */
    dma_buffer_t         ring_page;       /* CORB at offset 0, RIRB at HDA_RIRB_PAGE_OFFSET */
    uint16_t             corb_entries, rirb_entries;
    uint16_t             corb_write_pointer, rirb_read_pointer;
    uint8_t              input_streams, output_streams;
    pci_interrupt_mode_t interrupt_mode;
    device_t            *device;          /* the PCI function in the driver model, parent of its sound cards */
    wait_queue_t         verb_wait_queue;
    sleep_lock_t         lock;            /* verbs, RIRB parsing and INTCTL updates: the codec cards of one controller share it */
    uint8_t              suspended;       /* between the power callbacks: verbs and stream setup are refused */
    uint8_t              response_ready;  /* the solicited response of the verb in flight has arrived */
    uint8_t              verb_codec;      /* codec address of the verb in flight */
    uint32_t             response;
    volatile uint32_t    verb_in_flight;  /* read by the interrupt handler: unsolicited responses need the service hook */
    volatile uint32_t    unread_responses;
    int                  codec_count;
    hda_codec_t         *codecs[HDA_CODEC_MAXIMUM];
    hda_codec_t         *codec_by_address[HDA_CODEC_MAXIMUM];
};

/* hda.c: one verb to a codec node; 0 on timeout or while the controller is suspended. */
uint32_t hda_command(const hda_codec_t *codec, uint8_t node, uint32_t verb_and_payload);
void hda_set(const hda_codec_t *codec, uint8_t node, uint16_t verb, uint8_t payload);
void hda_set_wide(const hda_codec_t *codec, uint8_t node, uint8_t verb, uint16_t payload);
hda_widget_t *hda_widget(const hda_codec_t *codec, uint8_t node);

/* hda_route.c: jack detection, speaker/headphone and microphone switching, volume and mute (see docs/drivers/audio.md). */
/* Marks the paths each stream may use and which of them have working jack detection. */
void hda_routes_classify(hda_codec_t *codec);
/* Asks every detectable jack for unsolicited responses on plug and unplug. */
void hda_jacks_enable(const hda_codec_t *codec);
/* Reads the presence of the jacks named by tags (bit n: tag n); returns 1 when one changed. */
int  hda_jacks_sense(hda_codec_t *codec, uint64_t tags);
/* Programs pins, connection selects, the capture converter, volume and mute for the current jack state. */
void hda_routes_apply(hda_codec_t *codec);
/* Binds (format != 0) or unbinds (format == 0) the converters behind a direction's stream. */
void hda_converters_bind(hda_codec_t *codec, int direction, uint16_t format);
void hda_controls_add(hda_codec_t *codec);
/* Copies the jack states into the card's read-only jack controls. */
void hda_jack_controls_update(hda_codec_t *codec);
void hda_control_apply(sound_card_t *card, const sound_control_t *control);
/* The candidate path of a direction with the highest priority (analog first); NULL when the codec has none. */
const hda_path_t *hda_preferred_path(const hda_codec_t *codec, int is_output);
void hda_route_log(const hda_codec_t *codec);

#define HDA_ALL_TAGS UINT64_MAX
