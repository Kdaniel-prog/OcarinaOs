/* kernel/drivers/audio/hda.c — Intel HDA: every controller and codec, one card per codec (analog first), controller reset, interrupt-driven CORB/RIRB verbs, widget graph walk, period-interrupt BDL streams (see docs/drivers/audio.md). */
#include "hda.h"
#include "../../compatibility/linux/linux_uapi.h"
#include "sound_card.h"
#include "bus/pci.h"
#include "cpu/poll.h"
#include "mm/dma.h"
#include "mm/heap.h"
#include "mm/vmm.h"
#include "platform/serial.h"
#include <stddef.h>

#define HDA_PCI_CLASS_MULTIMEDIA          0x04
#define HDA_PCI_SUBCLASS_AUDIO            0x03

#define HDA_GLOBAL_CAPABILITIES           0x00
#define HDA_GLOBAL_CAPABILITIES_64_BIT    (1u << 0)    /* GCAP.64OK: 64-bit DMA addresses */
#define HDA_GLOBAL_CONTROL                0x08
#define HDA_STATE_CHANGE_STATUS           0x0E
#define HDA_INTERRUPT_CONTROL             0x20
#define HDA_INTERRUPT_STATUS              0x24
#define HDA_CORB_LOWER_BASE               0x40
#define HDA_CORB_UPPER_BASE               0x44
#define HDA_CORB_WRITE_POINTER            0x48
#define HDA_CORB_READ_POINTER             0x4A
#define HDA_CORB_CONTROL                  0x4C
#define HDA_CORB_SIZE                     0x4E
#define HDA_RIRB_LOWER_BASE               0x50
#define HDA_RIRB_UPPER_BASE               0x54
#define HDA_RIRB_WRITE_POINTER            0x58
#define HDA_RESPONSE_INTERRUPT_COUNT      0x5A
#define HDA_RIRB_CONTROL                  0x5C
#define HDA_RIRB_STATUS                   0x5D
#define HDA_RIRB_SIZE                     0x5E
#define HDA_STREAM_DESCRIPTORS            0x80
#define HDA_STREAM_DESCRIPTOR_SIZE        0x20

#define HDA_GLOBAL_CONTROL_RUNNING        (1u << 0)
#define HDA_INTERRUPT_GLOBAL_ENABLE       (1u << 31)
#define HDA_INTERRUPT_CONTROLLER          (1u << 30)
#define HDA_INPUT_STREAMS_SHIFT           8
#define HDA_OUTPUT_STREAMS_SHIFT          12
#define HDA_STREAM_COUNT_MASK             0xF
#define HDA_CODEC_MASK                    0x7FFF
#define HDA_RING_DMA_RUN                  0x02
#define HDA_RIRB_RESPONSE_INTERRUPT       0x01
#define HDA_RIRB_OVERRUN                  0x04
#define HDA_RING_POINTER_RESET            0x8000
#define HDA_RING_POINTER_MASK             0xFF
#define HDA_RING_SIZE_256_CAPABLE         0x40
#define HDA_RING_SIZE_16_CAPABLE          0x20
#define HDA_RING_SIZE_SELECT_256          0x02
#define HDA_RING_SIZE_SELECT_16           0x01
#define HDA_RING_SIZE_SELECT_2            0x00
#define HDA_RIRB_PAGE_OFFSET              1024

#define HDA_STREAM_CONTROL                0x00
#define HDA_STREAM_STATUS                 0x03
#define HDA_STREAM_POSITION               0x04
#define HDA_STREAM_CYCLIC_LENGTH          0x08
#define HDA_STREAM_LAST_VALID_INDEX       0x0C
#define HDA_STREAM_FORMAT                 0x12
#define HDA_STREAM_BDL_LOWER              0x18
#define HDA_STREAM_BDL_UPPER              0x1C
#define HDA_STREAM_CONTROL_RESET          (1u << 0)
#define HDA_STREAM_CONTROL_RUN            (1u << 1)
#define HDA_STREAM_CONTROL_INTERRUPT_ON_COMPLETION (1u << 2)
#define HDA_STREAM_STATUS_BUFFER_COMPLETE 0x04
#define HDA_STREAM_STATUS_ALL             0x1C
#define HDA_STREAM_TAG_SHIFT              20
#define HDA_STREAM_FORMAT_16BIT_STEREO    0x0011
#define HDA_STREAM_FORMAT_BASE_44100      (1u << 14)
#define HDA_BDL_INTERRUPT_ON_COMPLETION   1
#define HDA_SELF_TEST_PERIOD_BYTES        4096
#define HDA_SELF_TEST_PERIODS             2
#define HDA_INPUT_STREAM                  0
#define HDA_OUTPUT_STREAM                 1

#define HDA_VERB_GET_PARAMETER            0xF00
#define HDA_VERB_GET_CONNECTION_ENTRY     0xF02
#define HDA_VERB_GET_CONFIGURATION_DEFAULT 0xF1C
#define HDA_VERB_SET_CONNECTION_SELECT    0x701
#define HDA_VERB_SET_POWER_STATE          0x705
#define HDA_VERB_SET_STREAM_CHANNEL       0x706
#define HDA_VERB_SET_PIN_CONTROL          0x707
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

#define HDA_FUNCTION_TYPE_AUDIO           0x01
#define HDA_FUNCTION_TYPE_MASK            0xFF
#define HDA_WIDGET_TYPE_SHIFT             20
#define HDA_WIDGET_TYPE_MASK              0xF
#define HDA_WIDGET_OUTPUT                 0x0
#define HDA_WIDGET_INPUT                  0x1
#define HDA_WIDGET_MIXER                  0x2
#define HDA_WIDGET_SELECTOR               0x3
#define HDA_WIDGET_PIN                    0x4
#define HDA_WIDGET_INPUT_AMPLIFIER        (1u << 1)
#define HDA_WIDGET_OUTPUT_AMPLIFIER       (1u << 2)
#define HDA_WIDGET_AMPLIFIER_OVERRIDE     (1u << 3)
#define HDA_WIDGET_CONNECTION_LIST        (1u << 8)
#define HDA_WIDGET_DIGITAL                (1u << 9)
#define HDA_PIN_OUTPUT_CAPABLE            (1u << 4)
#define HDA_PIN_INPUT_CAPABLE             (1u << 5)
#define HDA_PIN_HDMI_CAPABLE              (1u << 7)
#define HDA_PIN_DISPLAY_PORT_CAPABLE      (1u << 24)
#define HDA_PIN_EAPD_CAPABLE              (1u << 16)
#define HDA_PIN_CONTROL_INPUT             0x20
#define HDA_PIN_CONTROL_OUTPUT            0x40
#define HDA_PIN_CONTROL_HEADPHONE         0x80
#define HDA_EAPD_ENABLE                   0x02
#define HDA_POWER_STATE_D0                0x00
#define HDA_CONFIGURATION_CONNECTIVITY_SHIFT 30
#define HDA_CONNECTIVITY_NONE             0x1
#define HDA_CONFIGURATION_DEVICE_SHIFT    20
#define HDA_CONFIGURATION_DEVICE_MASK     0xF
#define HDA_CONNECTION_LONG_FORM          0x80
#define HDA_CONNECTION_LENGTH_MASK        0x7F
#define HDA_CONNECTION_MAXIMUM            16
#define HDA_NODE_LIMIT                    256   /* verbs carry an 8-bit node ID */
#define HDA_PATH_MAXIMUM                  16
#define HDA_CODEC_MAXIMUM                 15    /* STATESTS has one bit per SDIN line */
#define HDA_CONTROLLER_MAXIMUM            4

#define HDA_AMPLIFIER_SET_OUTPUT          (1u << 15)
#define HDA_AMPLIFIER_SET_INPUT           (1u << 14)
#define HDA_AMPLIFIER_SET_BOTH_CHANNELS   (3u << 12)
#define HDA_AMPLIFIER_INDEX_SHIFT         8
#define HDA_AMPLIFIER_MUTE                (1u << 7)
#define HDA_AMPLIFIER_GAIN_MASK           0x7F
#define HDA_AMPLIFIER_STEPS_SHIFT         8
#define HDA_AMPLIFIER_STEP_SIZE_SHIFT     16

#define HDA_RESET_TIMEOUT_MICROSECONDS    100000
#define HDA_CODEC_WAKE_MICROSECONDS       1000
#define HDA_RING_TIMEOUT_MICROSECONDS     10000
#define HDA_VERB_TIMEOUT_MICROSECONDS     100000
#define HDA_SELF_TEST_TIMEOUT_TICKS       (2 * SYSTEM_TIMER_TICKS_PER_SECOND)
#define HDA_VERB_TIMEOUT_TICKS            (SYSTEM_TIMER_TICKS_PER_SECOND / 10 + 1)
#define HDA_DEFAULT_PLAYBACK_PERCENT      75
#define HDA_DEFAULT_CAPTURE_PERCENT       50
#define HDA_QUARTER_DECIBEL_TO_CENTIBEL   25

#define HDA_PATH_MAXIMUM_NODES 6
#define HDA_DEVICE_HEADPHONE   0x2         /* default device field of a pin's configuration default */

/* A widget chain from a converter to a pin: output paths run pin -> ... -> DAC, input paths ADC -> ... -> pin. */
typedef struct {
    int     is_output;
    uint8_t pin_node;
    uint8_t converter_node;
    uint8_t default_device;
    uint8_t is_digital;     /* the pin is HDMI, DisplayPort or S/PDIF */
    uint8_t node_count;
    uint8_t nodes[HDA_PATH_MAXIMUM_NODES];
    uint8_t connection_index[HDA_PATH_MAXIMUM_NODES];   /* connection taken from nodes[i] to nodes[i + 1] */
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
    uint32_t response;
    uint32_t response_extended;
} hda_response_t;

typedef struct {
    uint64_t address;
    uint32_t length;
    uint32_t interrupt_on_completion;
} hda_bdl_entry_t;

typedef struct {
    volatile uint8_t *registers;
    dma_buffer_t      descriptor_list;
    uint8_t           tag;
    uint8_t           interrupt_bit;      /* SIE/SIS bit: input streams first, then output streams */
    uint32_t          buffer_bytes;
    const hda_path_t *path;
} hda_stream_t;

typedef struct {
    uint8_t  node;
    uint8_t  index;
    uint32_t direction;                   /* HDA_AMPLIFIER_SET_OUTPUT or HDA_AMPLIFIER_SET_INPUT */
    uint32_t gain;
    int      muted;
} hda_amplifier_setting_t;

typedef struct hda_controller hda_controller_t;

/* One codec's audio function group, the paths found in it, and the sound card built on them. */
typedef struct {
    sound_card_t      card;
    hda_controller_t *controller;
    uint8_t           address;
    uint8_t           first_widget_node;
    uint8_t           widget_count;
    int               digital_only;       /* every output path ends at an HDMI, DisplayPort or S/PDIF pin */
    hda_widget_t     *widgets;
    hda_path_t        paths[HDA_PATH_MAXIMUM];
    int               path_count;
    hda_stream_t      streams[SOUND_DIRECTION_COUNT];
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
    sleep_lock_t         lock;            /* verbs and INTCTL updates: the codec cards of one controller share it */
    int                  codec_count;
    hda_codec_t         *codecs[HDA_CODEC_MAXIMUM];
};

static hda_controller_t *hda_controllers[HDA_CONTROLLER_MAXIMUM];
static int hda_controller_count = 0;

static void hda_zero(void *memory, size_t length) {
    uint8_t *bytes = memory;
    while (length--) *bytes++ = 0;
}

static uint8_t hda_read8(const hda_controller_t *controller, uint32_t offset) { return controller->registers[offset]; }
static uint16_t hda_read16(const hda_controller_t *controller, uint32_t offset) { return *(volatile uint16_t *)(controller->registers + offset); }
static uint32_t hda_read32(const hda_controller_t *controller, uint32_t offset) { return *(volatile uint32_t *)(controller->registers + offset); }
static void hda_write8(hda_controller_t *controller, uint32_t offset, uint8_t value) { controller->registers[offset] = value; }
static void hda_write16(hda_controller_t *controller, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(controller->registers + offset) = value; }
static void hda_write32(hda_controller_t *controller, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(controller->registers + offset) = value; }

static uint32_t hda_stream_read32(const hda_stream_t *stream, uint32_t offset) { return *(volatile uint32_t *)(stream->registers + offset); }
static void hda_stream_write16(const hda_stream_t *stream, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(stream->registers + offset) = value; }
static void hda_stream_write32(const hda_stream_t *stream, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(stream->registers + offset) = value; }

static int hda_response_arrived(void *context) {
    const hda_controller_t *controller = context;
    return (hda_read16(controller, HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK) != controller->rirb_read_pointer;
}

/* Sends one verb through the CORB and sleeps until the RIRB interrupt (or polls without one); the caller holds the controller lock. */
static uint32_t hda_command_locked(hda_controller_t *controller, uint32_t verb) {
    uint32_t *corb = (uint32_t *)controller->ring_page.virtual_address;
    volatile hda_response_t *rirb = (volatile hda_response_t *)((uint8_t *)controller->ring_page.virtual_address + HDA_RIRB_PAGE_OFFSET);
    // Responses that arrived after an earlier timeout are dropped, so this verb never takes another verb's answer.
    controller->rirb_read_pointer = hda_read16(controller, HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK;
    controller->corb_write_pointer = (uint16_t)((controller->corb_write_pointer + 1) % controller->corb_entries);
    corb[controller->corb_write_pointer] = verb;
    dma_memory_barrier();
    hda_write16(controller, HDA_CORB_WRITE_POINTER, controller->corb_write_pointer);
    if (controller->interrupt_mode != PCI_INTERRUPT_NONE) {
        if (!wait_queue_wait_timeout(&controller->verb_wait_queue, hda_response_arrived, controller, tick_count + HDA_VERB_TIMEOUT_TICKS))
            return 0;
    } else if (!POLL_UNTIL(hda_response_arrived(controller), HDA_VERB_TIMEOUT_MICROSECONDS)) {
        return 0;
    }
    controller->rirb_read_pointer = (uint16_t)((controller->rirb_read_pointer + 1) % controller->rirb_entries);
    uint32_t response = rirb[controller->rirb_read_pointer].response;
    hda_write8(controller, HDA_RIRB_STATUS, HDA_RIRB_RESPONSE_INTERRUPT | HDA_RIRB_OVERRUN);
    return response;
}

/* Returns 0 on timeout. */
static uint32_t hda_command(const hda_codec_t *codec, uint8_t node, uint32_t verb_and_payload) {
    hda_controller_t *controller = codec->controller;
    uint32_t verb = ((uint32_t)codec->address << 28) | ((uint32_t)node << 20) | (verb_and_payload & 0xFFFFF);
    sleep_lock_acquire(&controller->lock);
    uint32_t response = hda_command_locked(controller, verb);
    sleep_lock_release(&controller->lock);
    return response;
}

static uint32_t hda_get_parameter(const hda_codec_t *codec, uint8_t node, uint8_t parameter) {
    return hda_command(codec, node, ((uint32_t)HDA_VERB_GET_PARAMETER << 8) | parameter);
}

static void hda_set(const hda_codec_t *codec, uint8_t node, uint16_t verb, uint8_t payload) {
    hda_command(codec, node, ((uint32_t)verb << 8) | payload);
}

static void hda_set_wide(const hda_codec_t *codec, uint8_t node, uint8_t verb, uint16_t payload) {
    hda_command(codec, node, ((uint32_t)verb << 16) | payload);
}

/* INTCTL is shared by every stream of the controller, so its read-modify-write runs under the controller lock. */
static void hda_stream_interrupt_enable(hda_controller_t *controller, const hda_stream_t *stream, int enabled) {
    sleep_lock_acquire(&controller->lock);
    uint32_t control = hda_read32(controller, HDA_INTERRUPT_CONTROL);
    control = enabled ? control | (1u << stream->interrupt_bit) : control & ~(1u << stream->interrupt_bit);
    hda_write32(controller, HDA_INTERRUPT_CONTROL, control);
    sleep_lock_release(&controller->lock);
}

static uint16_t hda_select_ring_size(hda_controller_t *controller, uint32_t size_register) {
    uint8_t capability = hda_read8(controller, size_register);
    if (capability & HDA_RING_SIZE_256_CAPABLE) { hda_write8(controller, size_register, HDA_RING_SIZE_SELECT_256); return 256; }
    if (capability & HDA_RING_SIZE_16_CAPABLE) { hda_write8(controller, size_register, HDA_RING_SIZE_SELECT_16); return 16; }
    hda_write8(controller, size_register, HDA_RING_SIZE_SELECT_2);
    return 2;
}

static int hda_rings_stopped(const hda_controller_t *controller) {
    return !(hda_read8(controller, HDA_CORB_CONTROL) & HDA_RING_DMA_RUN) && !(hda_read8(controller, HDA_RIRB_CONTROL) & HDA_RING_DMA_RUN);
}

static int hda_setup_rings(hda_controller_t *controller) {
    if (!dma_allocate(1, controller->dma_limit, &controller->ring_page)) return 0;
    hda_write8(controller, HDA_CORB_CONTROL, 0);
    hda_write8(controller, HDA_RIRB_CONTROL, 0);
    if (!POLL_UNTIL(hda_rings_stopped(controller), HDA_RING_TIMEOUT_MICROSECONDS)) return 0;
    controller->corb_entries = hda_select_ring_size(controller, HDA_CORB_SIZE);
    controller->rirb_entries = hda_select_ring_size(controller, HDA_RIRB_SIZE);
    uint64_t corb_physical = controller->ring_page.physical_address;
    uint64_t rirb_physical = corb_physical + HDA_RIRB_PAGE_OFFSET;
    hda_write32(controller, HDA_CORB_LOWER_BASE, (uint32_t)corb_physical);
    hda_write32(controller, HDA_CORB_UPPER_BASE, (uint32_t)(corb_physical >> 32));
    hda_write32(controller, HDA_RIRB_LOWER_BASE, (uint32_t)rirb_physical);
    hda_write32(controller, HDA_RIRB_UPPER_BASE, (uint32_t)(rirb_physical >> 32));

    /* Some controllers never report the reset bit back, so the first wait may time out harmlessly. */
    hda_write16(controller, HDA_CORB_READ_POINTER, HDA_RING_POINTER_RESET);
    POLL_UNTIL(hda_read16(controller, HDA_CORB_READ_POINTER) & HDA_RING_POINTER_RESET, HDA_RING_TIMEOUT_MICROSECONDS);
    hda_write16(controller, HDA_CORB_READ_POINTER, 0);
    if (!POLL_UNTIL(!(hda_read16(controller, HDA_CORB_READ_POINTER) & HDA_RING_POINTER_RESET), HDA_RING_TIMEOUT_MICROSECONDS)) return 0;
    hda_write16(controller, HDA_CORB_WRITE_POINTER, 0);
    hda_write16(controller, HDA_RIRB_WRITE_POINTER, HDA_RING_POINTER_RESET);
    controller->corb_write_pointer = 0;
    controller->rirb_read_pointer = 0;

    /* One response per "interrupt": clearing RIRBSTS after each verb lets the CORB engine continue. */
    hda_write16(controller, HDA_RESPONSE_INTERRUPT_COUNT, 1);
    hda_write8(controller, HDA_CORB_CONTROL, HDA_RING_DMA_RUN);
    hda_write8(controller, HDA_RIRB_CONTROL, HDA_RING_DMA_RUN | HDA_RIRB_RESPONSE_INTERRUPT);
    return 1;
}

static int hda_reset_controller(hda_controller_t *controller) {
    hda_write8(controller, HDA_CORB_CONTROL, 0);
    hda_write8(controller, HDA_RIRB_CONTROL, 0);
    hda_write32(controller, HDA_GLOBAL_CONTROL, hda_read32(controller, HDA_GLOBAL_CONTROL) & ~HDA_GLOBAL_CONTROL_RUNNING);
    if (!POLL_UNTIL(!(hda_read32(controller, HDA_GLOBAL_CONTROL) & HDA_GLOBAL_CONTROL_RUNNING), HDA_RESET_TIMEOUT_MICROSECONDS)) return 0;
    hda_write32(controller, HDA_GLOBAL_CONTROL, hda_read32(controller, HDA_GLOBAL_CONTROL) | HDA_GLOBAL_CONTROL_RUNNING);
    if (!POLL_UNTIL(hda_read32(controller, HDA_GLOBAL_CONTROL) & HDA_GLOBAL_CONTROL_RUNNING, HDA_RESET_TIMEOUT_MICROSECONDS)) return 0;
    poll_delay_microseconds(HDA_CODEC_WAKE_MICROSECONDS);
    hda_write32(controller, HDA_INTERRUPT_CONTROL, 0);
    return POLL_UNTIL(hda_read16(controller, HDA_STATE_CHANGE_STATUS) & HDA_CODEC_MASK, HDA_RESET_TIMEOUT_MICROSECONDS);
}

static hda_widget_t *hda_widget(const hda_codec_t *codec, uint8_t node) {
    if (node < codec->first_widget_node || node >= codec->first_widget_node + codec->widget_count) return NULL;
    return &codec->widgets[node - codec->first_widget_node];
}

/* Range entries are taken as plain entries so that connection indexes stay valid for SET_CONNECTION_SELECT. */
static void hda_read_connections(const hda_codec_t *codec, hda_widget_t *widget) {
    if (!(widget->capabilities & HDA_WIDGET_CONNECTION_LIST)) return;
    uint32_t length_information = hda_get_parameter(codec, widget->node, HDA_PARAMETER_CONNECTION_LENGTH);
    int long_form = (length_information & HDA_CONNECTION_LONG_FORM) != 0;
    int length = (int)(length_information & HDA_CONNECTION_LENGTH_MASK);
    int entries_per_response = long_form ? 2 : 4;
    int entry_bits = long_form ? 16 : 8;
    uint32_t node_mask = long_form ? 0x7FFF : 0x7F;
    uint32_t response = 0;
    for (int entry_index = 0; entry_index < length && entry_index < HDA_CONNECTION_MAXIMUM; entry_index++) {
        if (entry_index % entries_per_response == 0)
            response = hda_command(codec, widget->node, ((uint32_t)HDA_VERB_GET_CONNECTION_ENTRY << 8) | (uint32_t)entry_index);
        uint32_t connected = (response >> ((entry_index % entries_per_response) * entry_bits)) & node_mask;
        // Verbs address 8-bit nodes: a wider long-form ID becomes 0 (the root, never a widget) but keeps its index.
        widget->connections[widget->connection_count++] = connected < HDA_NODE_LIMIT ? (uint8_t)connected : 0;
    }
}

static void hda_read_widget(const hda_codec_t *codec, hda_widget_t *widget, uint32_t default_input_amplifier, uint32_t default_output_amplifier) {
    widget->capabilities = hda_get_parameter(codec, widget->node, HDA_PARAMETER_WIDGET_CAPABILITIES);
    widget->type = (uint8_t)((widget->capabilities >> HDA_WIDGET_TYPE_SHIFT) & HDA_WIDGET_TYPE_MASK);
    widget->connection_count = 0;
    widget->pin_capabilities = 0;
    widget->configuration_default = 0;
    int override = (widget->capabilities & HDA_WIDGET_AMPLIFIER_OVERRIDE) != 0;
    widget->input_amplifier = override ? hda_get_parameter(codec, widget->node, HDA_PARAMETER_INPUT_AMPLIFIER) : default_input_amplifier;
    widget->output_amplifier = override ? hda_get_parameter(codec, widget->node, HDA_PARAMETER_OUTPUT_AMPLIFIER) : default_output_amplifier;
    if (widget->type == HDA_WIDGET_PIN) {
        widget->pin_capabilities = hda_get_parameter(codec, widget->node, HDA_PARAMETER_PIN_CAPABILITIES);
        widget->configuration_default = hda_command(codec, widget->node, (uint32_t)HDA_VERB_GET_CONFIGURATION_DEFAULT << 8);
    }
    hda_read_connections(codec, widget);
}

static int hda_read_widgets(hda_codec_t *codec, uint8_t function_group) {
    uint32_t node_count = hda_get_parameter(codec, function_group, HDA_PARAMETER_NODE_COUNT);
    codec->first_widget_node = (uint8_t)(node_count >> 16);
    codec->widget_count = (uint8_t)node_count;
    if ((uint32_t)codec->first_widget_node + codec->widget_count > HDA_NODE_LIMIT)
        codec->widget_count = (uint8_t)(HDA_NODE_LIMIT - codec->first_widget_node);
    codec->widgets = (hda_widget_t *)kmalloc(sizeof(hda_widget_t) * codec->widget_count);
    if (!codec->widgets) return 0;
    uint32_t default_input_amplifier = hda_get_parameter(codec, function_group, HDA_PARAMETER_INPUT_AMPLIFIER);
    uint32_t default_output_amplifier = hda_get_parameter(codec, function_group, HDA_PARAMETER_OUTPUT_AMPLIFIER);
    for (uint8_t widget_index = 0; widget_index < codec->widget_count; widget_index++) {
        codec->widgets[widget_index].node = (uint8_t)(codec->first_widget_node + widget_index);
        hda_read_widget(codec, &codec->widgets[widget_index], default_input_amplifier, default_output_amplifier);
    }
    return 1;
}

static int hda_pin_usable(const hda_widget_t *widget, uint32_t direction_capability) {
    return widget->type == HDA_WIDGET_PIN && (widget->pin_capabilities & direction_capability) &&
           (widget->configuration_default >> HDA_CONFIGURATION_CONNECTIVITY_SHIFT) != HDA_CONNECTIVITY_NONE;
}

/* Like Linux hda_codec digital pins: HDMI and DisplayPort pins, and S/PDIF pins (digital widget). */
static int hda_pin_digital(const hda_widget_t *pin) {
    return (pin->capabilities & HDA_WIDGET_DIGITAL) || (pin->pin_capabilities & (HDA_PIN_HDMI_CAPABLE | HDA_PIN_DISPLAY_PORT_CAPABLE));
}

/* Depth-first walk along connection lists; output paths end at any DAC, input paths at target_pin. */
static int hda_path_extend(const hda_codec_t *codec, hda_path_t *path, uint8_t target_pin) {
    const hda_widget_t *current = hda_widget(codec, path->nodes[path->node_count - 1]);
    if (!current || path->node_count >= HDA_PATH_MAXIMUM_NODES) return 0;
    for (uint8_t index = 0; index < current->connection_count; index++) {
        const hda_widget_t *next = hda_widget(codec, current->connections[index]);
        if (!next) continue;
        path->connection_index[path->node_count - 1] = index;
        path->nodes[path->node_count++] = next->node;
        if (path->is_output ? next->type == HDA_WIDGET_OUTPUT : next->node == target_pin) return 1;
        if ((next->type == HDA_WIDGET_MIXER || next->type == HDA_WIDGET_SELECTOR) && hda_path_extend(codec, path, target_pin)) return 1;
        path->node_count--;
    }
    return 0;
}

static void hda_add_path(hda_codec_t *codec, hda_path_t *path, const hda_widget_t *pin) {
    if (codec->path_count >= HDA_PATH_MAXIMUM) return;
    path->pin_node = pin->node;
    path->converter_node = path->is_output ? path->nodes[path->node_count - 1] : path->nodes[0];
    path->default_device = (uint8_t)((pin->configuration_default >> HDA_CONFIGURATION_DEVICE_SHIFT) & HDA_CONFIGURATION_DEVICE_MASK);
    path->is_digital = (uint8_t)hda_pin_digital(pin);
    codec->paths[codec->path_count++] = *path;
}

static void hda_discover_paths(hda_codec_t *codec) {
    for (uint8_t pin_index = 0; pin_index < codec->widget_count; pin_index++) {
        const hda_widget_t *pin = &codec->widgets[pin_index];
        hda_path_t path = { .is_output = 1, .node_count = 1, .nodes = { pin->node } };
        if (hda_pin_usable(pin, HDA_PIN_OUTPUT_CAPABLE) && hda_path_extend(codec, &path, 0)) hda_add_path(codec, &path, pin);
        if (!hda_pin_usable(pin, HDA_PIN_INPUT_CAPABLE)) continue;
        for (uint8_t adc_index = 0; adc_index < codec->widget_count; adc_index++) {
            if (codec->widgets[adc_index].type != HDA_WIDGET_INPUT) continue;
            hda_path_t input_path = { .is_output = 0, .node_count = 1, .nodes = { codec->widgets[adc_index].node } };
            if (hda_path_extend(codec, &input_path, pin->node)) { hda_add_path(codec, &input_path, pin); break; }
        }
    }
}

static uint8_t hda_find_audio_function_group(const hda_codec_t *codec) {
    uint32_t root_nodes = hda_get_parameter(codec, 0, HDA_PARAMETER_NODE_COUNT);
    uint32_t first = (root_nodes >> 16) & 0xFF, end = first + (root_nodes & 0xFF);
    if (end > HDA_NODE_LIMIT) end = HDA_NODE_LIMIT;
    for (uint32_t node = first; node < end; node++)
        if ((hda_get_parameter(codec, (uint8_t)node, HDA_PARAMETER_FUNCTION_TYPE) & HDA_FUNCTION_TYPE_MASK) == HDA_FUNCTION_TYPE_AUDIO)
            return (uint8_t)node;
    return 0;
}

/* Codec slot k of a controller takes stream descriptor k of each direction (input descriptors come first in MMIO and SIE). */
static void hda_setup_streams(hda_codec_t *codec, uint8_t slot) {
    const hda_controller_t *controller = codec->controller;
    hda_stream_t *input = &codec->streams[SOUND_DIRECTION_CAPTURE], *output = &codec->streams[SOUND_DIRECTION_PLAYBACK];
    volatile uint8_t *descriptors = controller->registers + HDA_STREAM_DESCRIPTORS;
    if (slot < controller->input_streams) input->registers = descriptors + slot * HDA_STREAM_DESCRIPTOR_SIZE;
    if (slot < controller->output_streams)
        output->registers = descriptors + (controller->input_streams + slot) * HDA_STREAM_DESCRIPTOR_SIZE;
    output->tag = (uint8_t)(1 + 2 * slot);
    input->tag = (uint8_t)(2 + 2 * slot);
    input->interrupt_bit = slot;
    output->interrupt_bit = (uint8_t)(controller->input_streams + slot);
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
    uint8_t control = HDA_PIN_CONTROL_INPUT;
    if (path->is_output) control = HDA_PIN_CONTROL_OUTPUT | (path->default_device == HDA_DEVICE_HEADPHONE ? HDA_PIN_CONTROL_HEADPHONE : 0);
    hda_set(codec, pin->node, HDA_VERB_SET_PIN_CONTROL, control);
    if (path->is_output && (pin->pin_capabilities & HDA_PIN_EAPD_CAPABLE)) hda_set(codec, pin->node, HDA_VERB_SET_EAPD, HDA_EAPD_ENABLE);
}

static void hda_set_amplifier(const hda_codec_t *codec, const hda_amplifier_setting_t *setting) {
    uint32_t payload = setting->direction | HDA_AMPLIFIER_SET_BOTH_CHANNELS | ((uint32_t)setting->index << HDA_AMPLIFIER_INDEX_SHIFT) |
                       (setting->muted ? HDA_AMPLIFIER_MUTE : 0) | (setting->gain & HDA_AMPLIFIER_GAIN_MASK);
    hda_set_wide(codec, setting->node, HDA_VERB_SET_AMPLIFIER, (uint16_t)payload);
}

/* The amplifier closest to the converter carries the volume: DAC output amp for playback, ADC input amp for capture. */
static const hda_widget_t *hda_path_volume_widget(const hda_codec_t *codec, const hda_path_t *path) {
    for (uint8_t step = 0; step < path->node_count; step++) {
        uint8_t position = path->is_output ? (uint8_t)(path->node_count - 1 - step) : step;
        const hda_widget_t *widget = hda_widget(codec, path->nodes[position]);
        if (widget->capabilities & (path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER)) return widget;
    }
    return NULL;
}

/* Puts gain_step and the mute on the volume amplifier; every other amplifier on the path sits at 0 dB, unmuted. */
static void hda_path_set_volume(const hda_codec_t *codec, const hda_path_t *path, uint32_t gain_step, int muted) {
    const hda_widget_t *volume_widget = hda_path_volume_widget(codec, path);
    uint32_t volume_capability = path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER;
    for (uint8_t position = 0; position < path->node_count; position++) {
        const hda_widget_t *widget = hda_widget(codec, path->nodes[position]);
        int has_next = position + 1 < path->node_count;
        uint32_t amplifier = path->is_output ? widget->output_amplifier : widget->input_amplifier;
        hda_amplifier_setting_t volume = {
            .node = widget->node, .index = (path->is_output || !has_next) ? 0 : path->connection_index[position],
            .direction = path->is_output ? HDA_AMPLIFIER_SET_OUTPUT : HDA_AMPLIFIER_SET_INPUT,
            .gain = widget == volume_widget ? gain_step : amplifier & HDA_AMPLIFIER_GAIN_MASK, .muted = widget == volume_widget && muted,
        };
        hda_amplifier_setting_t mixer_input = { .node = widget->node, .index = path->connection_index[position],
                                                .direction = HDA_AMPLIFIER_SET_INPUT, .gain = widget->input_amplifier & HDA_AMPLIFIER_GAIN_MASK };
        hda_amplifier_setting_t pin_output = { .node = widget->node, .direction = HDA_AMPLIFIER_SET_OUTPUT,
                                               .gain = widget->output_amplifier & HDA_AMPLIFIER_GAIN_MASK };
        if (widget->capabilities & volume_capability) hda_set_amplifier(codec, &volume);
        if (path->is_output && has_next && (widget->capabilities & HDA_WIDGET_INPUT_AMPLIFIER)) hda_set_amplifier(codec, &mixer_input);
        if (!path->is_output && (widget->capabilities & HDA_WIDGET_OUTPUT_AMPLIFIER)) hda_set_amplifier(codec, &pin_output);
    }
}

/* ── Streams ──────────────────────────────────────────────────────────── */

static hda_stream_t *hda_stream_of(sound_card_t *card, int direction) {
    return &((hda_codec_t *)card->driver_data)->streams[direction];
}

static int hda_stream_reset(const hda_stream_t *stream) {
    hda_stream_write32(stream, HDA_STREAM_CONTROL, HDA_STREAM_CONTROL_RESET);
    if (!POLL_UNTIL(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RESET, HDA_RING_TIMEOUT_MICROSECONDS)) return 0;
    hda_stream_write32(stream, HDA_STREAM_CONTROL, 0);
    return POLL_UNTIL(!(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RESET), HDA_RING_TIMEOUT_MICROSECONDS);
}

static uint32_t hda_stream_idle_control(const hda_stream_t *stream) {
    return ((uint32_t)stream->tag << HDA_STREAM_TAG_SHIFT) | HDA_STREAM_CONTROL_INTERRUPT_ON_COMPLETION;
}

/* One BDL entry per period, each with interrupt-on-completion: the stream raises exactly one interrupt per period. */
static int hda_stream_prepare(sound_card_t *card, int direction, const sound_stream_setup_t *setup) {
    hda_codec_t *codec = card->driver_data;
    hda_stream_t *stream = &codec->streams[direction];
    uint32_t periods = setup->buffer_bytes / setup->period_bytes;
    if (!stream->path || periods > SOUND_PERIODS_MAXIMUM) return -1;
    if (!stream->descriptor_list.virtual_address && !dma_allocate(1, codec->controller->dma_limit, &stream->descriptor_list)) return -1;
    if (!hda_stream_reset(stream)) return -1;
    hda_bdl_entry_t *entries = (hda_bdl_entry_t *)stream->descriptor_list.virtual_address;
    for (uint32_t entry = 0; entry < periods; entry++) {
        entries[entry].address = setup->buffer_physical + (uint64_t)entry * setup->period_bytes;
        entries[entry].length = setup->period_bytes;
        entries[entry].interrupt_on_completion = HDA_BDL_INTERRUPT_ON_COMPLETION;
    }
    dma_memory_barrier();
    uint16_t format = (uint16_t)(HDA_STREAM_FORMAT_16BIT_STEREO | (setup->rate == 44100 ? HDA_STREAM_FORMAT_BASE_44100 : 0));
    stream->buffer_bytes = setup->buffer_bytes;
    hda_stream_write32(stream, HDA_STREAM_BDL_LOWER, (uint32_t)stream->descriptor_list.physical_address);
    hda_stream_write32(stream, HDA_STREAM_BDL_UPPER, (uint32_t)(stream->descriptor_list.physical_address >> 32));
    hda_stream_write32(stream, HDA_STREAM_CYCLIC_LENGTH, setup->buffer_bytes);
    hda_stream_write16(stream, HDA_STREAM_LAST_VALID_INDEX, (uint16_t)(periods - 1));
    hda_stream_write16(stream, HDA_STREAM_FORMAT, format);
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream));
    hda_set_wide(codec, stream->path->converter_node, HDA_VERB_SET_CONVERTER_FORMAT, format);
    hda_set(codec, stream->path->converter_node, HDA_VERB_SET_STREAM_CHANNEL, (uint8_t)(stream->tag << 4));
    hda_stream_interrupt_enable(codec->controller, stream, 1);
    return 0;
}

static void hda_stream_start(sound_card_t *card, int direction) {
    const hda_stream_t *stream = hda_stream_of(card, direction);
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream) | HDA_STREAM_CONTROL_RUN);
}

/* Clearing RUN pauses the DMA engine; LPIB keeps its value, so a later RUN resumes where it stopped. */
static void hda_stream_stop(sound_card_t *card, int direction) {
    const hda_stream_t *stream = hda_stream_of(card, direction);
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream));
    POLL_UNTIL(!(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RUN), HDA_RING_TIMEOUT_MICROSECONDS);
}

static uint32_t hda_stream_position(sound_card_t *card, int direction) {
    const hda_stream_t *stream = hda_stream_of(card, direction);
    return stream->buffer_bytes ? hda_stream_read32(stream, HDA_STREAM_POSITION) % stream->buffer_bytes : 0;
}

static void hda_stream_close(sound_card_t *card, int direction) {
    hda_codec_t *codec = card->driver_data;
    const hda_stream_t *stream = &codec->streams[direction];
    hda_stream_interrupt_enable(codec->controller, stream, 0);
    if (stream->path) hda_set(codec, stream->path->converter_node, HDA_VERB_SET_STREAM_CHANNEL, 0);
}

/* Acknowledges the codec's streams named in INTSTS; returns 1 when one of them completed a period. */
static int hda_codec_interrupt(hda_codec_t *codec, uint32_t status) {
    int periods = 0;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        const hda_stream_t *stream = &codec->streams[direction];
        if (!stream->registers || !(status & (1u << stream->interrupt_bit))) continue;
        uint8_t stream_status = stream->registers[HDA_STREAM_STATUS];
        stream->registers[HDA_STREAM_STATUS] = stream_status & HDA_STREAM_STATUS_ALL;
        if (!(stream_status & HDA_STREAM_STATUS_BUFFER_COMPLETE)) continue;
        sound_period_elapsed(&codec->card, direction);
        periods = 1;
    }
    return periods;
}

/* RIRB responses wake the verb waiter; a stream's buffer-complete status is one elapsed period. */
static void hda_interrupt(void *context) {
    hda_controller_t *controller = context;
    uint32_t status = hda_read32(controller, HDA_INTERRUPT_STATUS);
    if (status & HDA_INTERRUPT_CONTROLLER) {
        hda_write8(controller, HDA_RIRB_STATUS, HDA_RIRB_RESPONSE_INTERRUPT | HDA_RIRB_OVERRUN);
        wait_queue_wake_all(&controller->verb_wait_queue);
    }
    int periods = 0;
    for (int slot = 0; slot < controller->codec_count; slot++) periods |= hda_codec_interrupt(controller->codecs[slot], status);
    if (periods) sound_card_interrupt();
}

/* ── Sound card glue ──────────────────────────────────────────────────── */

static void hda_control_apply(sound_card_t *card, const sound_control_t *control) {
    const hda_codec_t *codec = card->driver_data;
    const hda_path_t *path = codec->streams[control->direction].path;
    uint32_t gain = 0;
    int enabled = 1;
    for (int index = 0; index < card->control_count; index++) {
        const sound_control_t *sibling = &card->controls[index];
        if (sibling->direction != control->direction) continue;
        if (sibling->is_switch) enabled = sibling->value;
        else gain = (uint32_t)sibling->value;
    }
    if (path) hda_path_set_volume(codec, path, gain, !enabled);
}

static const sound_card_operations_t hda_card_operations = {
    .stream_prepare = hda_stream_prepare,
    .stream_start = hda_stream_start,
    .stream_stop = hda_stream_stop,
    .stream_position = hda_stream_position,
    .stream_close = hda_stream_close,
    .control_apply = hda_control_apply,
};

static void hda_control_add(hda_codec_t *codec, const char *name, sound_control_t description) {
    int length = 0;
    while (name[length] && length < (int)sizeof(description.name) - 1) { description.name[length] = name[length]; length++; }
    description.name[length] = '\0';
    codec->card.controls[codec->card.control_count++] = description;
}

/* Volume in amplifier steps with the codec's dB scale (Linux HDA_COMPOSE_AMP_VAL style), plus an on/off switch. */
static void hda_controls_add(hda_codec_t *codec, const hda_path_t *path) {
    int direction = path->is_output ? SOUND_DIRECTION_PLAYBACK : SOUND_DIRECTION_CAPTURE;
    int default_percent = path->is_output ? HDA_DEFAULT_PLAYBACK_PERCENT : HDA_DEFAULT_CAPTURE_PERCENT;
    const hda_widget_t *widget = hda_path_volume_widget(codec, path);
    if (widget) {
        uint32_t amplifier = path->is_output ? widget->output_amplifier : widget->input_amplifier;
        int32_t offset = (int32_t)(amplifier & HDA_AMPLIFIER_GAIN_MASK);
        int32_t steps = (int32_t)((amplifier >> HDA_AMPLIFIER_STEPS_SHIFT) & HDA_AMPLIFIER_GAIN_MASK);
        int32_t step_size = (int32_t)(((amplifier >> HDA_AMPLIFIER_STEP_SIZE_SHIFT) & HDA_AMPLIFIER_GAIN_MASK) + 1) * HDA_QUARTER_DECIBEL_TO_CENTIBEL;
        sound_control_t volume = { .direction = direction, .maximum = steps, .value = steps * default_percent / 100,
                                   .decibel_minimum = -offset * step_size, .decibel_step = step_size };
        if (steps) hda_control_add(codec, path->is_output ? "Master Playback Volume" : "Capture Volume", volume);
    }
    sound_control_t enable = { .direction = direction, .is_switch = 1, .maximum = 1, .value = 1 };
    hda_control_add(codec, path->is_output ? "Master Playback Switch" : "Capture Switch", enable);
}

/* Analog paths first: a codec with both drives its line or headphone jack, not its S/PDIF pin. */
static const hda_path_t *hda_preferred_path(const hda_codec_t *codec, int is_output) {
    const hda_path_t *digital = NULL;
    for (int path_index = 0; path_index < codec->path_count; path_index++) {
        const hda_path_t *path = &codec->paths[path_index];
        if (path->is_output != is_output) continue;
        if (!path->is_digital) return path;
        if (!digital) digital = path;
    }
    return digital;
}

/* Boot self-test: runs the stream on silence until LPIB advances (2 s at most, checked once per tick). */
static void hda_stream_self_test(hda_codec_t *codec, int direction) {
    dma_buffer_t buffer;
    if (!dma_allocate(HDA_SELF_TEST_PERIODS, codec->controller->dma_limit, &buffer)) return;
    hda_zero(buffer.virtual_address, HDA_SELF_TEST_PERIODS * HDA_SELF_TEST_PERIOD_BYTES);
    sound_stream_setup_t setup = { 48000, buffer.physical_address, HDA_SELF_TEST_PERIODS * HDA_SELF_TEST_PERIOD_BYTES,
                                   HDA_SELF_TEST_PERIOD_BYTES };
    const hda_stream_t *stream = &codec->streams[direction];
    int advanced = 0;
    if (hda_stream_prepare(&codec->card, direction, &setup) == 0) {
        hda_stream_start(&codec->card, direction);
        uint64_t deadline = tick_count + HDA_SELF_TEST_TIMEOUT_TICKS;
        while (!advanced && tick_count < deadline) {
            advanced = hda_stream_read32(stream, HDA_STREAM_POSITION) != 0;
            if (!advanced) sched_sleep_until(tick_count + 1);
        }
    }
    uint32_t position = hda_stream_read32(stream, HDA_STREAM_POSITION);
    hda_stream_stop(&codec->card, direction);
    hda_stream_close(&codec->card, direction);
    hda_stream_reset(stream);
    stream->registers[HDA_STREAM_STATUS] = HDA_STREAM_STATUS_ALL;
    dma_free(buffer.physical_address, HDA_SELF_TEST_PERIODS);
    serial_puts(direction == SOUND_DIRECTION_PLAYBACK ? "[HDA] playback DMA " : "[HDA] capture DMA ");
    if (!advanced) {
        serial_puts("did not advance\n");
        return;
    }
    serial_puts("running, position=");
    serial_put_decimal(position);
    serial_puts("\n");
}

static void hda_card_register(hda_codec_t *codec) {
    sound_card_t *card = &codec->card;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (codec->streams[direction].registers)
            codec->streams[direction].path = hda_preferred_path(codec, direction == SOUND_DIRECTION_PLAYBACK);
    card->driver = "HDA-Intel";
    card->name = codec->digital_only ? "HDA Intel HDMI" : "HDA Intel";
    card->long_name = codec->digital_only ? "Intel High Definition Audio, HDMI/DisplayPort" : "Intel High Definition Audio";
    card->mixer_name = "HDA codec";
    card->operations = &hda_card_operations;
    card->driver_data = codec;
    card->rates = SOUND_RATE_44100 | SOUND_RATE_48000;
    card->dma_limit = codec->controller->dma_limit;
    card->can_pause = 1;
    card->parent = codec->controller->device;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        const hda_path_t *path = codec->streams[direction].path;
        if (!path) continue;
        card->has_direction[direction] = 1;
        hda_path_enable(codec, path);
        hda_controls_add(codec, path);
    }
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (card->has_direction[direction]) hda_stream_self_test(codec, direction);
    if (sound_card_register(card) != 0) serial_puts("[HDA] /dev/snd registration failed\n");
}

static void hda_codec_release(hda_codec_t *codec) {
    if (codec->widgets) kfree(codec->widgets);
    kfree(codec);
}

static void hda_codec_log(const hda_codec_t *codec) {
    serial_puts("[HDA] codec ");
    serial_put_decimal(codec->address);
    serial_puts(": ");
    serial_put_decimal((uint64_t)codec->path_count);
    serial_puts(" paths from ");
    serial_put_decimal(codec->widget_count);
    serial_puts(codec->digital_only ? " widgets, digital outputs only\n" : " widgets\n");
}

/* Reads one codec's widget graph; a codec without an audio function group or without paths (a modem) is dropped. */
static void hda_codec_probe(hda_controller_t *controller, uint8_t address) {
    hda_codec_t *codec = kmalloc(sizeof(hda_codec_t));
    if (!codec) return;
    hda_zero(codec, sizeof(*codec));
    codec->controller = controller;
    codec->address = address;
    serial_puts("[HDA] codec ");
    serial_put_decimal(address);
    serial_puts(" vendor=0x");
    serial_put_hex(hda_get_parameter(codec, 0, HDA_PARAMETER_VENDOR_ID), 8);
    serial_puts("\n");
    uint8_t function_group = hda_find_audio_function_group(codec);
    if (!function_group || !hda_read_widgets(codec, function_group)) {
        serial_puts("[HDA] no audio function group\n");
        hda_codec_release(codec);
        return;
    }
    hda_set(codec, function_group, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
    hda_discover_paths(codec);
    const hda_path_t *output = hda_preferred_path(codec, 1);
    codec->digital_only = output && output->is_digital;
    hda_codec_log(codec);
    if (!codec->path_count || controller->codec_count == HDA_CODEC_MAXIMUM) {
        hda_codec_release(codec);
        return;
    }
    hda_setup_streams(codec, (uint8_t)controller->codec_count);
    controller->codecs[controller->codec_count++] = codec;
}

static hda_controller_t *hda_controller_start(const pci_device_t *device, const pci_bar_t *bar) {
    hda_controller_t *controller = kmalloc(sizeof(hda_controller_t));
    if (!controller) return NULL;
    hda_zero(controller, sizeof(*controller));
    controller->verb_wait_queue = (wait_queue_t)WAIT_QUEUE_INITIALIZER;
    controller->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    controller->device = device->driver_model_device;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    controller->registers = (volatile uint8_t *)vmm_map_mmio(bar->address, bar->size);
    if (!controller->registers) {
        kfree(controller);
        return NULL;
    }
    controller->dma_limit = (hda_read16(controller, HDA_GLOBAL_CAPABILITIES) & HDA_GLOBAL_CAPABILITIES_64_BIT)
        ? DMA_LIMIT_64_BIT : DMA_LIMIT_32_BIT;
    if (hda_reset_controller(controller) && hda_setup_rings(controller)) return controller;
    serial_puts("[HDA] controller reset failed\n");
    if (controller->ring_page.virtual_address) dma_free(controller->ring_page.physical_address, 1);
    kfree(controller);
    return NULL;
}

static int hda_controller_probe(device_t *model_device) {
    const pci_device_t *device = pci_device_of(model_device);
    pci_bar_t bar;
    if (hda_controller_count == HDA_CONTROLLER_MAXIMUM) return -ENOSPC;
    if (!pci_read_bar(device, 0, &bar) || bar.is_io_space) return -ENODEV;
    hda_controller_t *controller = hda_controller_start(device, &bar);
    if (!controller) return -EIO;
    model_device->driver_data = controller;
    hda_controllers[hda_controller_count++] = controller;
    uint16_t capabilities = hda_read16(controller, HDA_GLOBAL_CAPABILITIES);
    controller->input_streams = (uint8_t)((capabilities >> HDA_INPUT_STREAMS_SHIFT) & HDA_STREAM_COUNT_MASK);
    controller->output_streams = (uint8_t)((capabilities >> HDA_OUTPUT_STREAMS_SHIFT) & HDA_STREAM_COUNT_MASK);
    controller->interrupt_mode = pci_attach_interrupt(device, hda_interrupt, controller);
    if (controller->interrupt_mode != PCI_INTERRUPT_NONE)
        hda_write32(controller, HDA_INTERRUPT_CONTROL, HDA_INTERRUPT_GLOBAL_ENABLE | HDA_INTERRUPT_CONTROLLER);
    uint16_t codecs = hda_read16(controller, HDA_STATE_CHANGE_STATUS) & HDA_CODEC_MASK;
    for (uint8_t address = 0; address < HDA_CODEC_MAXIMUM; address++)
        if (codecs & (1u << address)) hda_codec_probe(controller, address);
    return 0;
}

static void hda_register_cards(int digital_only) {
    for (int controller_index = 0; controller_index < hda_controller_count; controller_index++) {
        const hda_controller_t *controller = hda_controllers[controller_index];
        for (int slot = 0; slot < controller->codec_count; slot++)
            if (controller->codecs[slot]->digital_only == digital_only) hda_card_register(controller->codecs[slot]);
    }
}

/* Every controller and codec first, then analog cards before HDMI-only ones, so card 0 is the jack even beside a GPU. */
/* Linux azx_shutdown: no interrupts, no command or response ring, and the controller in reset stops every stream. */
static void hda_shutdown(device_t *device) {
    hda_controller_t *controller = device->driver_data;
    hda_write32(controller, HDA_INTERRUPT_CONTROL, 0);
    hda_write8(controller, HDA_CORB_CONTROL, 0);
    hda_write8(controller, HDA_RIRB_CONTROL, 0);
    hda_write32(controller, HDA_GLOBAL_CONTROL, hda_read32(controller, HDA_GLOBAL_CONTROL) & ~HDA_GLOBAL_CONTROL_RUNNING);
}

static const pci_device_id_t hda_identifiers[] = { PCI_CLASS_ENTRY(HDA_PCI_CLASS_MULTIMEDIA, HDA_PCI_SUBCLASS_AUDIO), PCI_TABLE_END };
static device_driver_t hda_driver = {
    .name = "snd_hda_intel", .bus = &pci_bus_type, .identifiers = hda_identifiers, .probe = hda_controller_probe, .shutdown = hda_shutdown,
};

void hda_initialize(void) {
    driver_register(&hda_driver);
    hda_register_cards(0);
    hda_register_cards(1);
}
