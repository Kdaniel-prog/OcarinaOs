/* hal/audio/hda.c — Intel HDA: controller reset, interrupt-driven CORB/RIRB verbs, widget graph walk, period-interrupt BDL streams (see docs/drivers/audio.md). */
#include "hda.h"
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
#define HDA_GLOBAL_CAPABILITIES_64_BIT    (1u << 0)    /* GCAP.64OK: 64-bit DMA addresses */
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
#define HDA_PIN_OUTPUT_CAPABLE            (1u << 4)
#define HDA_PIN_INPUT_CAPABLE             (1u << 5)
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

static volatile uint8_t *hda_registers;
static dma_buffer_t hda_ring_page;          /* CORB at offset 0, RIRB at HDA_RIRB_PAGE_OFFSET */
static uint16_t hda_corb_entries, hda_rirb_entries;
static uint16_t hda_corb_write_pointer, hda_rirb_read_pointer;
static uint8_t hda_codec_address;
static hda_widget_t *hda_widgets;
static uint8_t hda_first_widget_node, hda_widget_count;
static hda_path_t hda_paths[HDA_PATH_MAXIMUM];
static int hda_paths_found = 0;
static hda_stream_t hda_streams[2];
static pci_interrupt_mode_t hda_interrupt_mode = PCI_INTERRUPT_NONE;
static wait_queue_t hda_verb_wait_queue = WAIT_QUEUE_INITIALIZER;
static sound_card_t hda_card;

static uint8_t hda_read8(uint32_t offset) { return hda_registers[offset]; }
static uint16_t hda_read16(uint32_t offset) { return *(volatile uint16_t *)(hda_registers + offset); }
static uint32_t hda_read32(uint32_t offset) { return *(volatile uint32_t *)(hda_registers + offset); }
static void hda_write8(uint32_t offset, uint8_t value) { hda_registers[offset] = value; }
static void hda_write16(uint32_t offset, uint16_t value) { *(volatile uint16_t *)(hda_registers + offset) = value; }
static void hda_write32(uint32_t offset, uint32_t value) { *(volatile uint32_t *)(hda_registers + offset) = value; }

static uint32_t hda_stream_read32(const hda_stream_t *stream, uint32_t offset) { return *(volatile uint32_t *)(stream->registers + offset); }
static void hda_stream_write16(const hda_stream_t *stream, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(stream->registers + offset) = value; }
static void hda_stream_write32(const hda_stream_t *stream, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(stream->registers + offset) = value; }

static int hda_response_arrived(void *context) {
    (void)context;
    return (hda_read16(HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK) != hda_rirb_read_pointer;
}

/* Sends one verb through the CORB and sleeps until the RIRB interrupt (or polls without one); returns 0 on timeout. */
static uint32_t hda_command(uint8_t node, uint32_t verb_and_payload) {
    uint32_t *corb = (uint32_t *)hda_ring_page.virtual_address;
    volatile hda_response_t *rirb = (volatile hda_response_t *)((uint8_t *)hda_ring_page.virtual_address + HDA_RIRB_PAGE_OFFSET);
    // Responses that arrived after an earlier timeout are dropped, so this verb never takes another verb's answer.
    hda_rirb_read_pointer = hda_read16(HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK;
    hda_corb_write_pointer = (uint16_t)((hda_corb_write_pointer + 1) % hda_corb_entries);
    corb[hda_corb_write_pointer] = ((uint32_t)hda_codec_address << 28) | ((uint32_t)node << 20) | (verb_and_payload & 0xFFFFF);
    dma_memory_barrier();
    hda_write16(HDA_CORB_WRITE_POINTER, hda_corb_write_pointer);
    if (hda_interrupt_mode != PCI_INTERRUPT_NONE) {
        if (!wait_queue_wait_timeout(&hda_verb_wait_queue, hda_response_arrived, NULL, tick_count + HDA_VERB_TIMEOUT_TICKS)) return 0;
    } else if (!POLL_UNTIL(hda_response_arrived(NULL), HDA_VERB_TIMEOUT_MICROSECONDS)) {
        return 0;
    }
    hda_rirb_read_pointer = (uint16_t)((hda_rirb_read_pointer + 1) % hda_rirb_entries);
    uint32_t response = rirb[hda_rirb_read_pointer].response;
    hda_write8(HDA_RIRB_STATUS, HDA_RIRB_RESPONSE_INTERRUPT | HDA_RIRB_OVERRUN);
    return response;
}

static uint32_t hda_get_parameter(uint8_t node, uint8_t parameter) {
    return hda_command(node, ((uint32_t)HDA_VERB_GET_PARAMETER << 8) | parameter);
}

static void hda_set(uint8_t node, uint16_t verb, uint8_t payload) { hda_command(node, ((uint32_t)verb << 8) | payload); }

static void hda_set_wide(uint8_t node, uint8_t verb, uint16_t payload) { hda_command(node, ((uint32_t)verb << 16) | payload); }

static uint16_t hda_select_ring_size(uint32_t size_register) {
    uint8_t capability = hda_read8(size_register);
    if (capability & HDA_RING_SIZE_256_CAPABLE) { hda_write8(size_register, HDA_RING_SIZE_SELECT_256); return 256; }
    if (capability & HDA_RING_SIZE_16_CAPABLE) { hda_write8(size_register, HDA_RING_SIZE_SELECT_16); return 16; }
    hda_write8(size_register, HDA_RING_SIZE_SELECT_2);
    return 2;
}

static int hda_setup_rings(void) {
    if (!dma_allocate(1, hda_card.dma_limit, &hda_ring_page)) return 0;
    hda_write8(HDA_CORB_CONTROL, 0);
    hda_write8(HDA_RIRB_CONTROL, 0);
    if (!POLL_UNTIL(!(hda_read8(HDA_CORB_CONTROL) & HDA_RING_DMA_RUN) && !(hda_read8(HDA_RIRB_CONTROL) & HDA_RING_DMA_RUN),
                    HDA_RING_TIMEOUT_MICROSECONDS)) return 0;
    hda_corb_entries = hda_select_ring_size(HDA_CORB_SIZE);
    hda_rirb_entries = hda_select_ring_size(HDA_RIRB_SIZE);
    uint64_t corb_physical = hda_ring_page.physical_address;
    uint64_t rirb_physical = corb_physical + HDA_RIRB_PAGE_OFFSET;
    hda_write32(HDA_CORB_LOWER_BASE, (uint32_t)corb_physical);
    hda_write32(HDA_CORB_UPPER_BASE, (uint32_t)(corb_physical >> 32));
    hda_write32(HDA_RIRB_LOWER_BASE, (uint32_t)rirb_physical);
    hda_write32(HDA_RIRB_UPPER_BASE, (uint32_t)(rirb_physical >> 32));

    /* Some controllers never report the reset bit back, so the first wait may time out harmlessly. */
    hda_write16(HDA_CORB_READ_POINTER, HDA_RING_POINTER_RESET);
    POLL_UNTIL(hda_read16(HDA_CORB_READ_POINTER) & HDA_RING_POINTER_RESET, HDA_RING_TIMEOUT_MICROSECONDS);
    hda_write16(HDA_CORB_READ_POINTER, 0);
    if (!POLL_UNTIL(!(hda_read16(HDA_CORB_READ_POINTER) & HDA_RING_POINTER_RESET), HDA_RING_TIMEOUT_MICROSECONDS)) return 0;
    hda_write16(HDA_CORB_WRITE_POINTER, 0);
    hda_write16(HDA_RIRB_WRITE_POINTER, HDA_RING_POINTER_RESET);
    hda_corb_write_pointer = 0;
    hda_rirb_read_pointer = 0;

    /* One response per "interrupt": clearing RIRBSTS after each verb lets the CORB engine continue. */
    hda_write16(HDA_RESPONSE_INTERRUPT_COUNT, 1);
    hda_write8(HDA_CORB_CONTROL, HDA_RING_DMA_RUN);
    hda_write8(HDA_RIRB_CONTROL, HDA_RING_DMA_RUN | HDA_RIRB_RESPONSE_INTERRUPT);
    return 1;
}

static int hda_reset_controller(void) {
    hda_write8(HDA_CORB_CONTROL, 0);
    hda_write8(HDA_RIRB_CONTROL, 0);
    hda_write32(HDA_GLOBAL_CONTROL, hda_read32(HDA_GLOBAL_CONTROL) & ~HDA_GLOBAL_CONTROL_RUNNING);
    if (!POLL_UNTIL(!(hda_read32(HDA_GLOBAL_CONTROL) & HDA_GLOBAL_CONTROL_RUNNING), HDA_RESET_TIMEOUT_MICROSECONDS)) return 0;
    hda_write32(HDA_GLOBAL_CONTROL, hda_read32(HDA_GLOBAL_CONTROL) | HDA_GLOBAL_CONTROL_RUNNING);
    if (!POLL_UNTIL(hda_read32(HDA_GLOBAL_CONTROL) & HDA_GLOBAL_CONTROL_RUNNING, HDA_RESET_TIMEOUT_MICROSECONDS)) return 0;
    poll_delay_microseconds(HDA_CODEC_WAKE_MICROSECONDS);
    hda_write32(HDA_INTERRUPT_CONTROL, 0);
    return POLL_UNTIL(hda_read16(HDA_STATE_CHANGE_STATUS) & HDA_CODEC_MASK, HDA_RESET_TIMEOUT_MICROSECONDS);
}

static hda_widget_t *hda_widget(uint8_t node) {
    if (node < hda_first_widget_node || node >= hda_first_widget_node + hda_widget_count) return NULL;
    return &hda_widgets[node - hda_first_widget_node];
}

/* Range entries are taken as plain entries so that connection indexes stay valid for SET_CONNECTION_SELECT. */
static void hda_read_connections(hda_widget_t *widget) {
    if (!(widget->capabilities & HDA_WIDGET_CONNECTION_LIST)) return;
    uint32_t length_information = hda_get_parameter(widget->node, HDA_PARAMETER_CONNECTION_LENGTH);
    int long_form = (length_information & HDA_CONNECTION_LONG_FORM) != 0;
    int length = (int)(length_information & HDA_CONNECTION_LENGTH_MASK);
    int entries_per_response = long_form ? 2 : 4;
    int entry_bits = long_form ? 16 : 8;
    uint32_t node_mask = long_form ? 0x7FFF : 0x7F;
    uint32_t response = 0;
    for (int entry_index = 0; entry_index < length && entry_index < HDA_CONNECTION_MAXIMUM; entry_index++) {
        if (entry_index % entries_per_response == 0)
            response = hda_command(widget->node, ((uint32_t)HDA_VERB_GET_CONNECTION_ENTRY << 8) | (uint32_t)entry_index);
        uint32_t connected = (response >> ((entry_index % entries_per_response) * entry_bits)) & node_mask;
        // Verbs address 8-bit nodes: a wider long-form ID becomes 0 (the root, never a widget) but keeps its index.
        widget->connections[widget->connection_count++] = connected < HDA_NODE_LIMIT ? (uint8_t)connected : 0;
    }
}

static int hda_read_widgets(uint8_t function_group) {
    uint32_t node_count = hda_get_parameter(function_group, HDA_PARAMETER_NODE_COUNT);
    hda_first_widget_node = (uint8_t)(node_count >> 16);
    hda_widget_count = (uint8_t)node_count;
    if ((uint32_t)hda_first_widget_node + hda_widget_count > HDA_NODE_LIMIT) hda_widget_count = (uint8_t)(HDA_NODE_LIMIT - hda_first_widget_node);
    hda_widgets = (hda_widget_t *)kmalloc(sizeof(hda_widget_t) * hda_widget_count);
    if (!hda_widgets) return 0;
    uint32_t default_input_amplifier = hda_get_parameter(function_group, HDA_PARAMETER_INPUT_AMPLIFIER);
    uint32_t default_output_amplifier = hda_get_parameter(function_group, HDA_PARAMETER_OUTPUT_AMPLIFIER);
    for (uint8_t widget_index = 0; widget_index < hda_widget_count; widget_index++) {
        hda_widget_t *widget = &hda_widgets[widget_index];
        widget->node = (uint8_t)(hda_first_widget_node + widget_index);
        widget->capabilities = hda_get_parameter(widget->node, HDA_PARAMETER_WIDGET_CAPABILITIES);
        widget->type = (uint8_t)((widget->capabilities >> HDA_WIDGET_TYPE_SHIFT) & HDA_WIDGET_TYPE_MASK);
        widget->connection_count = 0;
        widget->pin_capabilities = 0;
        widget->configuration_default = 0;
        int override = (widget->capabilities & HDA_WIDGET_AMPLIFIER_OVERRIDE) != 0;
        widget->input_amplifier = override ? hda_get_parameter(widget->node, HDA_PARAMETER_INPUT_AMPLIFIER) : default_input_amplifier;
        widget->output_amplifier = override ? hda_get_parameter(widget->node, HDA_PARAMETER_OUTPUT_AMPLIFIER) : default_output_amplifier;
        if (widget->type == HDA_WIDGET_PIN) {
            widget->pin_capabilities = hda_get_parameter(widget->node, HDA_PARAMETER_PIN_CAPABILITIES);
            widget->configuration_default = hda_command(widget->node, (uint32_t)HDA_VERB_GET_CONFIGURATION_DEFAULT << 8);
        }
        hda_read_connections(widget);
    }
    return 1;
}

static int hda_pin_usable(const hda_widget_t *widget, uint32_t direction_capability) {
    return widget->type == HDA_WIDGET_PIN && (widget->pin_capabilities & direction_capability) &&
           (widget->configuration_default >> HDA_CONFIGURATION_CONNECTIVITY_SHIFT) != HDA_CONNECTIVITY_NONE;
}

/* Depth-first walk along connection lists; output paths end at any DAC, input paths at target_pin. */
static int hda_path_extend(hda_path_t *path, uint8_t target_pin) {
    const hda_widget_t *current = hda_widget(path->nodes[path->node_count - 1]);
    if (!current || path->node_count >= HDA_PATH_MAXIMUM_NODES) return 0;
    for (uint8_t index = 0; index < current->connection_count; index++) {
        const hda_widget_t *next = hda_widget(current->connections[index]);
        if (!next) continue;
        path->connection_index[path->node_count - 1] = index;
        path->nodes[path->node_count++] = next->node;
        if (path->is_output ? next->type == HDA_WIDGET_OUTPUT : next->node == target_pin) return 1;
        if ((next->type == HDA_WIDGET_MIXER || next->type == HDA_WIDGET_SELECTOR) && hda_path_extend(path, target_pin)) return 1;
        path->node_count--;
    }
    return 0;
}

static void hda_add_path(hda_path_t *path, const hda_widget_t *pin) {
    if (hda_paths_found >= HDA_PATH_MAXIMUM) return;
    path->pin_node = pin->node;
    path->converter_node = path->is_output ? path->nodes[path->node_count - 1] : path->nodes[0];
    path->default_device = (uint8_t)((pin->configuration_default >> HDA_CONFIGURATION_DEVICE_SHIFT) & HDA_CONFIGURATION_DEVICE_MASK);
    hda_paths[hda_paths_found++] = *path;
}

static void hda_discover_paths(void) {
    for (uint8_t pin_index = 0; pin_index < hda_widget_count; pin_index++) {
        const hda_widget_t *pin = &hda_widgets[pin_index];
        hda_path_t path = { .is_output = 1, .node_count = 1, .nodes = { pin->node } };
        if (hda_pin_usable(pin, HDA_PIN_OUTPUT_CAPABLE) && hda_path_extend(&path, 0)) hda_add_path(&path, pin);
        if (!hda_pin_usable(pin, HDA_PIN_INPUT_CAPABLE)) continue;
        for (uint8_t adc_index = 0; adc_index < hda_widget_count; adc_index++) {
            if (hda_widgets[adc_index].type != HDA_WIDGET_INPUT) continue;
            hda_path_t input_path = { .is_output = 0, .node_count = 1, .nodes = { hda_widgets[adc_index].node } };
            if (hda_path_extend(&input_path, pin->node)) { hda_add_path(&input_path, pin); break; }
        }
    }
}

static uint8_t hda_find_audio_function_group(void) {
    uint32_t root_nodes = hda_get_parameter(0, HDA_PARAMETER_NODE_COUNT);
    uint32_t first = (root_nodes >> 16) & 0xFF, end = first + (root_nodes & 0xFF);
    if (end > HDA_NODE_LIMIT) end = HDA_NODE_LIMIT;
    for (uint32_t node = first; node < end; node++)
        if ((hda_get_parameter((uint8_t)node, HDA_PARAMETER_FUNCTION_TYPE) & HDA_FUNCTION_TYPE_MASK) == HDA_FUNCTION_TYPE_AUDIO)
            return (uint8_t)node;
    return 0;
}

static void hda_setup_streams(void) {
    uint16_t capabilities = hda_read16(HDA_GLOBAL_CAPABILITIES);
    uint32_t input_streams = (capabilities >> HDA_INPUT_STREAMS_SHIFT) & HDA_STREAM_COUNT_MASK;
    uint32_t output_streams = (capabilities >> HDA_OUTPUT_STREAMS_SHIFT) & HDA_STREAM_COUNT_MASK;
    if (input_streams) hda_streams[HDA_INPUT_STREAM].registers = hda_registers + HDA_STREAM_DESCRIPTORS;
    if (output_streams)
        hda_streams[HDA_OUTPUT_STREAM].registers = hda_registers + HDA_STREAM_DESCRIPTORS + input_streams * HDA_STREAM_DESCRIPTOR_SIZE;
    hda_streams[HDA_INPUT_STREAM].tag = 2;
    hda_streams[HDA_OUTPUT_STREAM].tag = 1;
    hda_streams[HDA_INPUT_STREAM].interrupt_bit = 0;
    hda_streams[HDA_OUTPUT_STREAM].interrupt_bit = (uint8_t)input_streams;
}

static void hda_path_enable(const hda_path_t *path) {
    for (uint8_t position = 0; position < path->node_count; position++) {
        const hda_widget_t *widget = hda_widget(path->nodes[position]);
        hda_set(widget->node, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
        if (position + 1 < path->node_count && widget->connection_count > 1 && widget->type != HDA_WIDGET_MIXER)
            hda_set(widget->node, HDA_VERB_SET_CONNECTION_SELECT, path->connection_index[position]);
    }
    const hda_widget_t *pin = hda_widget(path->pin_node);
    uint8_t control = HDA_PIN_CONTROL_INPUT;
    if (path->is_output) control = HDA_PIN_CONTROL_OUTPUT | (path->default_device == HDA_DEVICE_HEADPHONE ? HDA_PIN_CONTROL_HEADPHONE : 0);
    hda_set(pin->node, HDA_VERB_SET_PIN_CONTROL, control);
    if (path->is_output && (pin->pin_capabilities & HDA_PIN_EAPD_CAPABLE)) hda_set(pin->node, HDA_VERB_SET_EAPD, HDA_EAPD_ENABLE);
}

static void hda_set_amplifier(uint8_t node, uint32_t direction, uint8_t index, uint32_t gain, int muted) {
    uint32_t payload = direction | HDA_AMPLIFIER_SET_BOTH_CHANNELS | ((uint32_t)index << HDA_AMPLIFIER_INDEX_SHIFT) |
                       (muted ? HDA_AMPLIFIER_MUTE : 0) | (gain & HDA_AMPLIFIER_GAIN_MASK);
    hda_set_wide(node, HDA_VERB_SET_AMPLIFIER, (uint16_t)payload);
}

/* The amplifier closest to the converter carries the volume: DAC output amp for playback, ADC input amp for capture. */
static const hda_widget_t *hda_path_volume_widget(const hda_path_t *path) {
    for (uint8_t step = 0; step < path->node_count; step++) {
        uint8_t position = path->is_output ? (uint8_t)(path->node_count - 1 - step) : step;
        const hda_widget_t *widget = hda_widget(path->nodes[position]);
        if (widget->capabilities & (path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER)) return widget;
    }
    return NULL;
}

/* Puts gain_step and the mute on the volume amplifier; every other amplifier on the path sits at 0 dB, unmuted. */
static void hda_path_set_volume(const hda_path_t *path, uint32_t gain_step, int muted) {
    const hda_widget_t *volume_widget = hda_path_volume_widget(path);
    for (uint8_t position = 0; position < path->node_count; position++) {
        const hda_widget_t *widget = hda_widget(path->nodes[position]);
        int has_next = position + 1 < path->node_count;
        uint32_t volume_capability = path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER;
        uint32_t amplifier = path->is_output ? widget->output_amplifier : widget->input_amplifier;
        uint8_t volume_index = (path->is_output || !has_next) ? 0 : path->connection_index[position];
        if (widget->capabilities & volume_capability)
            hda_set_amplifier(widget->node, path->is_output ? HDA_AMPLIFIER_SET_OUTPUT : HDA_AMPLIFIER_SET_INPUT, volume_index,
                              widget == volume_widget ? gain_step : amplifier & HDA_AMPLIFIER_GAIN_MASK, widget == volume_widget && muted);
        if (path->is_output && has_next && (widget->capabilities & HDA_WIDGET_INPUT_AMPLIFIER))
            hda_set_amplifier(widget->node, HDA_AMPLIFIER_SET_INPUT, path->connection_index[position],
                              widget->input_amplifier & HDA_AMPLIFIER_GAIN_MASK, 0);
        if (!path->is_output && (widget->capabilities & HDA_WIDGET_OUTPUT_AMPLIFIER))
            hda_set_amplifier(widget->node, HDA_AMPLIFIER_SET_OUTPUT, 0, widget->output_amplifier & HDA_AMPLIFIER_GAIN_MASK, 0);
    }
}

/* ── Streams ──────────────────────────────────────────────────────────── */

static hda_stream_t *hda_stream_for(int direction) {
    return &hda_streams[direction == SOUND_DIRECTION_PLAYBACK ? HDA_OUTPUT_STREAM : HDA_INPUT_STREAM];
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
    (void)card;
    hda_stream_t *stream = hda_stream_for(direction);
    uint32_t periods = setup->buffer_bytes / setup->period_bytes;
    if (!stream->path || periods > SOUND_PERIODS_MAXIMUM) return -1;
    if (!stream->descriptor_list.virtual_address && !dma_allocate(1, hda_card.dma_limit, &stream->descriptor_list)) return -1;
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
    hda_set_wide(stream->path->converter_node, HDA_VERB_SET_CONVERTER_FORMAT, format);
    hda_set(stream->path->converter_node, HDA_VERB_SET_STREAM_CHANNEL, (uint8_t)(stream->tag << 4));
    hda_write32(HDA_INTERRUPT_CONTROL, hda_read32(HDA_INTERRUPT_CONTROL) | (1u << stream->interrupt_bit));
    return 0;
}

static void hda_stream_start(sound_card_t *card, int direction) {
    (void)card;
    const hda_stream_t *stream = hda_stream_for(direction);
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream) | HDA_STREAM_CONTROL_RUN);
}

/* Clearing RUN pauses the DMA engine; LPIB keeps its value, so a later RUN resumes where it stopped. */
static void hda_stream_stop(sound_card_t *card, int direction) {
    (void)card;
    const hda_stream_t *stream = hda_stream_for(direction);
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream));
    POLL_UNTIL(!(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RUN), HDA_RING_TIMEOUT_MICROSECONDS);
}

static uint32_t hda_stream_position(sound_card_t *card, int direction) {
    (void)card;
    const hda_stream_t *stream = hda_stream_for(direction);
    return stream->buffer_bytes ? hda_stream_read32(stream, HDA_STREAM_POSITION) % stream->buffer_bytes : 0;
}

static void hda_stream_close(sound_card_t *card, int direction) {
    (void)card;
    const hda_stream_t *stream = hda_stream_for(direction);
    hda_write32(HDA_INTERRUPT_CONTROL, hda_read32(HDA_INTERRUPT_CONTROL) & ~(1u << stream->interrupt_bit));
    if (stream->path) hda_set(stream->path->converter_node, HDA_VERB_SET_STREAM_CHANNEL, 0);
}

/* RIRB responses wake the verb waiter; a stream's buffer-complete status is one elapsed period. */
static void hda_interrupt(void *context) {
    (void)context;
    uint32_t status = hda_read32(HDA_INTERRUPT_STATUS);
    if (status & HDA_INTERRUPT_CONTROLLER) {
        hda_write8(HDA_RIRB_STATUS, HDA_RIRB_RESPONSE_INTERRUPT | HDA_RIRB_OVERRUN);
        wait_queue_wake_all(&hda_verb_wait_queue);
    }
    int periods = 0;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        const hda_stream_t *stream = hda_stream_for(direction);
        if (!stream->registers || !(status & (1u << stream->interrupt_bit))) continue;
        uint8_t stream_status = stream->registers[HDA_STREAM_STATUS];
        stream->registers[HDA_STREAM_STATUS] = stream_status & HDA_STREAM_STATUS_ALL;
        if (!(stream_status & HDA_STREAM_STATUS_BUFFER_COMPLETE)) continue;
        sound_period_elapsed(&hda_card, direction);
        periods = 1;
    }
    if (periods) sound_card_interrupt();
}

/* ── Sound card glue ──────────────────────────────────────────────────── */

static void hda_control_apply(sound_card_t *card, const sound_control_t *control) {
    const hda_path_t *path = hda_stream_for(control->direction)->path;
    uint32_t gain = 0;
    int enabled = 1;
    for (int index = 0; index < card->control_count; index++) {
        const sound_control_t *sibling = &card->controls[index];
        if (sibling->direction != control->direction) continue;
        if (sibling->is_switch) enabled = sibling->value;
        else gain = (uint32_t)sibling->value;
    }
    if (path) hda_path_set_volume(path, gain, !enabled);
}

static const sound_card_operations_t hda_card_operations = {
    .stream_prepare = hda_stream_prepare,
    .stream_start = hda_stream_start,
    .stream_stop = hda_stream_stop,
    .stream_position = hda_stream_position,
    .stream_close = hda_stream_close,
    .control_apply = hda_control_apply,
};

static void hda_control_add(const char *name, int direction, int is_switch, int32_t maximum, int32_t value,
                            int32_t decibel_minimum, int32_t decibel_step) {
    sound_control_t *control = &hda_card.controls[hda_card.control_count++];
    int length = 0;
    while (name[length] && length < (int)sizeof(control->name) - 1) { control->name[length] = name[length]; length++; }
    control->name[length] = '\0';
    control->direction = direction;
    control->is_switch = is_switch;
    control->maximum = maximum;
    control->value = value;
    control->decibel_minimum = decibel_minimum;
    control->decibel_step = decibel_step;
}

/* Volume in amplifier steps with the codec's dB scale (Linux HDA_COMPOSE_AMP_VAL style), plus an on/off switch. */
static void hda_controls_add(const hda_path_t *path, const char *volume_name, const char *switch_name, int default_percent) {
    int direction = path->is_output ? SOUND_DIRECTION_PLAYBACK : SOUND_DIRECTION_CAPTURE;
    const hda_widget_t *widget = hda_path_volume_widget(path);
    if (widget) {
        uint32_t amplifier = path->is_output ? widget->output_amplifier : widget->input_amplifier;
        int32_t offset = (int32_t)(amplifier & HDA_AMPLIFIER_GAIN_MASK);
        int32_t steps = (int32_t)((amplifier >> HDA_AMPLIFIER_STEPS_SHIFT) & HDA_AMPLIFIER_GAIN_MASK);
        int32_t step_size = (int32_t)(((amplifier >> HDA_AMPLIFIER_STEP_SIZE_SHIFT) & HDA_AMPLIFIER_GAIN_MASK) + 1) * HDA_QUARTER_DECIBEL_TO_CENTIBEL;
        if (steps) hda_control_add(volume_name, direction, 0, steps, steps * default_percent / 100, -offset * step_size, step_size);
    }
    hda_control_add(switch_name, direction, 1, 1, 1, 0, 0);
}

static const hda_path_t *hda_first_path(int is_output) {
    for (int path_index = 0; path_index < hda_paths_found; path_index++)
        if (hda_paths[path_index].is_output == is_output) return &hda_paths[path_index];
    return NULL;
}

/* Boot self-test: runs the stream on silence until LPIB advances (2 s at most, checked once per tick). */
static void hda_stream_self_test(int direction) {
    dma_buffer_t buffer;
    if (!dma_allocate(HDA_SELF_TEST_PERIODS, hda_card.dma_limit, &buffer)) return;
    for (uint32_t byte = 0; byte < HDA_SELF_TEST_PERIODS * HDA_SELF_TEST_PERIOD_BYTES; byte++) ((uint8_t *)buffer.virtual_address)[byte] = 0;
    sound_stream_setup_t setup = { 48000, buffer.physical_address, HDA_SELF_TEST_PERIODS * HDA_SELF_TEST_PERIOD_BYTES,
                                   HDA_SELF_TEST_PERIOD_BYTES };
    const hda_stream_t *stream = hda_stream_for(direction);
    int advanced = 0;
    if (hda_stream_prepare(&hda_card, direction, &setup) == 0) {
        hda_stream_start(&hda_card, direction);
        uint64_t deadline = tick_count + HDA_SELF_TEST_TIMEOUT_TICKS;
        while (!advanced && tick_count < deadline) {
            advanced = hda_stream_read32(stream, HDA_STREAM_POSITION) != 0;
            if (!advanced) sched_sleep_until(tick_count + 1);
        }
    }
    uint32_t position = hda_stream_read32(stream, HDA_STREAM_POSITION);
    hda_stream_stop(&hda_card, direction);
    hda_stream_close(&hda_card, direction);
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

static void hda_card_register(void) {
    const hda_path_t *output = hda_first_path(1), *input = hda_first_path(0);
    hda_streams[HDA_OUTPUT_STREAM].path = hda_streams[HDA_OUTPUT_STREAM].registers ? output : NULL;
    hda_streams[HDA_INPUT_STREAM].path = hda_streams[HDA_INPUT_STREAM].registers ? input : NULL;
    hda_card.driver = "HDA-Intel";
    hda_card.name = "HDA Intel";
    hda_card.long_name = "Intel High Definition Audio";
    hda_card.mixer_name = "HDA codec";
    hda_card.operations = &hda_card_operations;
    hda_card.rates = SOUND_RATE_44100 | SOUND_RATE_48000;
    hda_card.can_pause = 1;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        const hda_path_t *path = hda_stream_for(direction)->path;
        if (!path) continue;
        hda_card.has_direction[direction] = 1;
        hda_path_enable(path);
        if (direction == SOUND_DIRECTION_PLAYBACK) hda_controls_add(path, "Master Playback Volume", "Master Playback Switch", HDA_DEFAULT_PLAYBACK_PERCENT);
        else hda_controls_add(path, "Capture Volume", "Capture Switch", HDA_DEFAULT_CAPTURE_PERCENT);
    }
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (hda_card.has_direction[direction]) hda_stream_self_test(direction);
    if (sound_card_register(&hda_card) != 0) serial_puts("[HDA] /dev/snd registration failed\n");
}

void hda_initialize(void) {
    const pci_device_t *device = pci_find_next_by_class(HDA_PCI_CLASS_MULTIMEDIA, HDA_PCI_SUBCLASS_AUDIO, NULL);
    pci_bar_t bar;
    if (!device || !pci_read_bar(device, 0, &bar) || bar.is_io_space) return;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    hda_registers = (volatile uint8_t *)vmm_map_mmio(bar.address, bar.size);
    if (!hda_registers) return;
    hda_card.dma_limit = (hda_read16(HDA_GLOBAL_CAPABILITIES) & HDA_GLOBAL_CAPABILITIES_64_BIT) ? DMA_LIMIT_64_BIT : DMA_LIMIT_32_BIT;
    if (!hda_reset_controller() || !hda_setup_rings()) {
        serial_puts("[HDA] controller reset failed\n");
        if (hda_ring_page.virtual_address) dma_free(hda_ring_page.physical_address, 1);
        return;
    }
    hda_interrupt_mode = pci_attach_interrupt(device, hda_interrupt, NULL);
    if (hda_interrupt_mode != PCI_INTERRUPT_NONE) hda_write32(HDA_INTERRUPT_CONTROL, HDA_INTERRUPT_GLOBAL_ENABLE | HDA_INTERRUPT_CONTROLLER);
    uint16_t codecs = hda_read16(HDA_STATE_CHANGE_STATUS) & HDA_CODEC_MASK;
    while (!(codecs & (1u << hda_codec_address))) hda_codec_address++;
    serial_puts("[HDA] codec ");
    serial_put_decimal(hda_codec_address);
    serial_puts(" vendor=0x");
    serial_put_hex(hda_get_parameter(0, HDA_PARAMETER_VENDOR_ID), 8);
    serial_puts("\n");

    uint8_t function_group = hda_find_audio_function_group();
    if (!function_group || !hda_read_widgets(function_group)) {
        serial_puts("[HDA] no audio function group\n");
        return;
    }
    hda_set(function_group, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
    hda_discover_paths();
    hda_setup_streams();
    serial_puts("[HDA] ");
    serial_put_decimal((uint64_t)hda_paths_found);
    serial_puts(" paths from ");
    serial_put_decimal(hda_widget_count);
    serial_puts(" widgets\n");
    hda_card_register();
}
