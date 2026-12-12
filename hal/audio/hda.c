/* hal/audio/hda.c — Intel HDA: controller reset, CORB/RIRB verbs, widget graph walk, BDL stream DMA (see docs/drivers/audio.md). */
#include "hda.h"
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
#define HDA_STREAM_POSITION               0x04
#define HDA_STREAM_CYCLIC_LENGTH          0x08
#define HDA_STREAM_LAST_VALID_INDEX       0x0C
#define HDA_STREAM_FORMAT                 0x12
#define HDA_STREAM_BDL_LOWER              0x18
#define HDA_STREAM_BDL_UPPER              0x1C
#define HDA_STREAM_CONTROL_RESET          (1u << 0)
#define HDA_STREAM_CONTROL_RUN            (1u << 1)
#define HDA_STREAM_TAG_SHIFT              20
#define HDA_STREAM_FORMAT_48KHZ_16BIT_STEREO 0x0011
#define HDA_STREAM_BUFFER_PAGES           16
#define HDA_STREAM_BDL_ENTRIES            2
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
#define HDA_PATH_MAXIMUM                  16

#define HDA_AMPLIFIER_SET_OUTPUT          (1u << 15)
#define HDA_AMPLIFIER_SET_INPUT           (1u << 14)
#define HDA_AMPLIFIER_SET_BOTH_CHANNELS   (3u << 12)
#define HDA_AMPLIFIER_INDEX_SHIFT         8
#define HDA_AMPLIFIER_MUTE                (1u << 7)
#define HDA_AMPLIFIER_GAIN_MASK           0x7F
#define HDA_AMPLIFIER_STEPS_SHIFT         8

#define HDA_RESET_TIMEOUT_MICROSECONDS    100000
#define HDA_CODEC_WAKE_MICROSECONDS       1000
#define HDA_RING_TIMEOUT_MICROSECONDS     10000
#define HDA_VERB_TIMEOUT_MICROSECONDS     100000
#define HDA_SELF_TEST_TIMEOUT_MICROSECONDS 2000000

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
    dma_buffer_t      buffer;
    dma_buffer_t      descriptor_list;
    uint8_t           tag;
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

static uint8_t hda_read8(uint32_t offset) { return hda_registers[offset]; }
static uint16_t hda_read16(uint32_t offset) { return *(volatile uint16_t *)(hda_registers + offset); }
static uint32_t hda_read32(uint32_t offset) { return *(volatile uint32_t *)(hda_registers + offset); }
static void hda_write8(uint32_t offset, uint8_t value) { hda_registers[offset] = value; }
static void hda_write16(uint32_t offset, uint16_t value) { *(volatile uint16_t *)(hda_registers + offset) = value; }
static void hda_write32(uint32_t offset, uint32_t value) { *(volatile uint32_t *)(hda_registers + offset) = value; }

static uint32_t hda_stream_read32(const hda_stream_t *stream, uint32_t offset) { return *(volatile uint32_t *)(stream->registers + offset); }
static void hda_stream_write16(const hda_stream_t *stream, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(stream->registers + offset) = value; }
static void hda_stream_write32(const hda_stream_t *stream, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(stream->registers + offset) = value; }

/* Sends one verb through the CORB and polls the RIRB for its response; returns 0 on timeout. */
static uint32_t hda_command(uint8_t node, uint32_t verb_and_payload) {
    uint32_t *corb = (uint32_t *)hda_ring_page.virtual_address;
    volatile hda_response_t *rirb = (volatile hda_response_t *)((uint8_t *)hda_ring_page.virtual_address + HDA_RIRB_PAGE_OFFSET);
    hda_corb_write_pointer = (uint16_t)((hda_corb_write_pointer + 1) % hda_corb_entries);
    corb[hda_corb_write_pointer] = ((uint32_t)hda_codec_address << 28) | ((uint32_t)node << 20) | (verb_and_payload & 0xFFFFF);
    dma_memory_barrier();
    hda_write16(HDA_CORB_WRITE_POINTER, hda_corb_write_pointer);
    if (!POLL_UNTIL((hda_read16(HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK) != hda_rirb_read_pointer,
                    HDA_VERB_TIMEOUT_MICROSECONDS)) return 0;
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
    if (!dma_allocate(1, &hda_ring_page)) return 0;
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
        uint32_t entry = response >> ((entry_index % entries_per_response) * entry_bits);
        widget->connections[widget->connection_count++] = (uint8_t)(entry & node_mask);
    }
}

static int hda_read_widgets(uint8_t function_group) {
    uint32_t node_count = hda_get_parameter(function_group, HDA_PARAMETER_NODE_COUNT);
    hda_first_widget_node = (uint8_t)(node_count >> 16);
    hda_widget_count = (uint8_t)node_count;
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
    uint8_t first = (uint8_t)(root_nodes >> 16);
    for (uint8_t node = first; node < first + (uint8_t)root_nodes; node++)
        if ((hda_get_parameter(node, HDA_PARAMETER_FUNCTION_TYPE) & HDA_FUNCTION_TYPE_MASK) == HDA_FUNCTION_TYPE_AUDIO) return node;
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
}

int hda_initialize(void) {
    const pci_device_t *device = pci_find_next_by_class(HDA_PCI_CLASS_MULTIMEDIA, HDA_PCI_SUBCLASS_AUDIO, NULL);
    pci_bar_t bar;
    if (!device || !pci_read_bar(device, 0, &bar) || bar.is_io_space) return 0;
    pci_enable(device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    hda_registers = (volatile uint8_t *)vmm_map_mmio(bar.address, bar.size);
    if (!hda_reset_controller() || !hda_setup_rings()) {
        serial_puts("[HDA] controller reset failed\n");
        if (hda_ring_page.virtual_address) dma_free(hda_ring_page.physical_address, 1);
        return 0;
    }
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
        return 0;
    }
    hda_set(function_group, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
    hda_discover_paths();
    hda_setup_streams();
    serial_puts("[HDA] ");
    serial_put_decimal((uint64_t)hda_paths_found);
    serial_puts(" paths from ");
    serial_put_decimal(hda_widget_count);
    serial_puts(" widgets\n");
    return 1;
}

int hda_path_count(void) { return hda_paths_found; }

const hda_path_t *hda_path_at(int index) { return (index >= 0 && index < hda_paths_found) ? &hda_paths[index] : NULL; }

void hda_path_enable(const hda_path_t *path, int enabled) {
    for (uint8_t position = 0; position < path->node_count; position++) {
        const hda_widget_t *widget = hda_widget(path->nodes[position]);
        hda_set(widget->node, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
        if (position + 1 < path->node_count && widget->connection_count > 1 && widget->type != HDA_WIDGET_MIXER)
            hda_set(widget->node, HDA_VERB_SET_CONNECTION_SELECT, path->connection_index[position]);
    }
    const hda_widget_t *pin = hda_widget(path->pin_node);
    uint8_t control = 0;
    if (enabled && path->is_output)
        control = HDA_PIN_CONTROL_OUTPUT | (path->default_device == HDA_DEVICE_HEADPHONE ? HDA_PIN_CONTROL_HEADPHONE : 0);
    if (enabled && !path->is_output) control = HDA_PIN_CONTROL_INPUT;
    hda_set(pin->node, HDA_VERB_SET_PIN_CONTROL, control);
    if (path->is_output && (pin->pin_capabilities & HDA_PIN_EAPD_CAPABLE))
        hda_set(pin->node, HDA_VERB_SET_EAPD, enabled ? HDA_EAPD_ENABLE : 0);
}

static void hda_set_amplifier(uint8_t node, uint32_t direction, uint8_t index, uint32_t gain, int muted) {
    uint32_t payload = direction | HDA_AMPLIFIER_SET_BOTH_CHANNELS | ((uint32_t)index << HDA_AMPLIFIER_INDEX_SHIFT) |
                       (muted ? HDA_AMPLIFIER_MUTE : 0) | (gain & HDA_AMPLIFIER_GAIN_MASK);
    hda_set_wide(node, HDA_VERB_SET_AMPLIFIER, (uint16_t)payload);
}

/* The amplifier closest to the converter carries the volume; every other amplifier on the path sits at 0 dB. */
void hda_path_set_volume(const hda_path_t *path, int volume_percent, int muted) {
    int volume_applied = 0;
    for (uint8_t step = 0; step < path->node_count; step++) {
        uint8_t position = path->is_output ? (uint8_t)(path->node_count - 1 - step) : step;
        const hda_widget_t *widget = hda_widget(path->nodes[position]);
        int has_next = position + 1 < path->node_count;
        uint32_t volume_capability = path->is_output ? HDA_WIDGET_OUTPUT_AMPLIFIER : HDA_WIDGET_INPUT_AMPLIFIER;
        uint32_t amplifier = path->is_output ? widget->output_amplifier : widget->input_amplifier;
        uint32_t zero_decibel = amplifier & HDA_AMPLIFIER_GAIN_MASK;
        uint32_t steps = (amplifier >> HDA_AMPLIFIER_STEPS_SHIFT) & HDA_AMPLIFIER_GAIN_MASK;
        uint8_t volume_index = (path->is_output || !has_next) ? 0 : path->connection_index[position];
        if (widget->capabilities & volume_capability) {
            int carries_volume = !volume_applied;
            volume_applied = 1;
            hda_set_amplifier(widget->node, path->is_output ? HDA_AMPLIFIER_SET_OUTPUT : HDA_AMPLIFIER_SET_INPUT, volume_index,
                              carries_volume ? steps * (uint32_t)volume_percent / 100 : zero_decibel, carries_volume && muted);
        }
        if (path->is_output && has_next && (widget->capabilities & HDA_WIDGET_INPUT_AMPLIFIER))
            hda_set_amplifier(widget->node, HDA_AMPLIFIER_SET_INPUT, path->connection_index[position],
                              widget->input_amplifier & HDA_AMPLIFIER_GAIN_MASK, 0);
        if (!path->is_output && (widget->capabilities & HDA_WIDGET_OUTPUT_AMPLIFIER))
            hda_set_amplifier(widget->node, HDA_AMPLIFIER_SET_OUTPUT, 0, widget->output_amplifier & HDA_AMPLIFIER_GAIN_MASK, 0);
    }
}

static hda_stream_t *hda_stream_for(int is_output) { return &hda_streams[is_output ? HDA_OUTPUT_STREAM : HDA_INPUT_STREAM]; }

int16_t *hda_stream_buffer(int is_output, uint32_t *byte_count) {
    hda_stream_t *stream = hda_stream_for(is_output);
    if (!stream->registers) return NULL;
    if (!stream->buffer.virtual_address) {
        if (!dma_allocate(1, &stream->descriptor_list)) return NULL;
        if (!dma_allocate(HDA_STREAM_BUFFER_PAGES, &stream->buffer)) {
            dma_free(stream->descriptor_list.physical_address, 1);
            return NULL;
        }
    }
    *byte_count = HDA_STREAM_BUFFER_PAGES * 4096u;
    return (int16_t *)stream->buffer.virtual_address;
}

static int hda_stream_reset(const hda_stream_t *stream) {
    hda_stream_write32(stream, HDA_STREAM_CONTROL, HDA_STREAM_CONTROL_RESET);
    if (!POLL_UNTIL(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RESET, HDA_RING_TIMEOUT_MICROSECONDS)) return 0;
    hda_stream_write32(stream, HDA_STREAM_CONTROL, 0);
    return POLL_UNTIL(!(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RESET), HDA_RING_TIMEOUT_MICROSECONDS);
}

/* Programs a cyclic two-entry BDL over the stream buffer, binds the converter to the stream tag and sets RUN. */
int hda_stream_start(const hda_path_t *path) {
    hda_stream_t *stream = hda_stream_for(path->is_output);
    uint32_t byte_count;
    if (!hda_stream_buffer(path->is_output, &byte_count) || !hda_stream_reset(stream)) return 0;
    hda_bdl_entry_t *entries = (hda_bdl_entry_t *)stream->descriptor_list.virtual_address;
    for (int entry = 0; entry < HDA_STREAM_BDL_ENTRIES; entry++) {
        entries[entry].address = stream->buffer.physical_address + (uint64_t)entry * (byte_count / HDA_STREAM_BDL_ENTRIES);
        entries[entry].length = byte_count / HDA_STREAM_BDL_ENTRIES;
        entries[entry].interrupt_on_completion = 0;
    }
    dma_memory_barrier();
    hda_stream_write32(stream, HDA_STREAM_BDL_LOWER, (uint32_t)stream->descriptor_list.physical_address);
    hda_stream_write32(stream, HDA_STREAM_BDL_UPPER, (uint32_t)(stream->descriptor_list.physical_address >> 32));
    hda_stream_write32(stream, HDA_STREAM_CYCLIC_LENGTH, byte_count);
    hda_stream_write16(stream, HDA_STREAM_LAST_VALID_INDEX, HDA_STREAM_BDL_ENTRIES - 1);
    hda_stream_write16(stream, HDA_STREAM_FORMAT, HDA_STREAM_FORMAT_48KHZ_16BIT_STEREO);
    hda_stream_write32(stream, HDA_STREAM_CONTROL, (uint32_t)stream->tag << HDA_STREAM_TAG_SHIFT);
    hda_set_wide(path->converter_node, HDA_VERB_SET_CONVERTER_FORMAT, HDA_STREAM_FORMAT_48KHZ_16BIT_STEREO);
    hda_set(path->converter_node, HDA_VERB_SET_STREAM_CHANNEL, (uint8_t)(stream->tag << 4));
    hda_stream_write32(stream, HDA_STREAM_CONTROL, ((uint32_t)stream->tag << HDA_STREAM_TAG_SHIFT) | HDA_STREAM_CONTROL_RUN);
    return 1;
}

void hda_stream_stop(const hda_path_t *path) {
    hda_stream_t *stream = hda_stream_for(path->is_output);
    if (!stream->registers) return;
    hda_stream_write32(stream, HDA_STREAM_CONTROL, (uint32_t)stream->tag << HDA_STREAM_TAG_SHIFT);
    POLL_UNTIL(!(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RUN), HDA_RING_TIMEOUT_MICROSECONDS);
    hda_set(path->converter_node, HDA_VERB_SET_STREAM_CHANNEL, 0);
}

int hda_stream_wait_for_position(const hda_path_t *path, uint32_t minimum_position, uint32_t timeout_microseconds) {
    const hda_stream_t *stream = hda_stream_for(path->is_output);
    return POLL_UNTIL(hda_stream_read32(stream, HDA_STREAM_POSITION) >= minimum_position, timeout_microseconds);
}

void hda_stream_self_test(const hda_path_t *path) {
    uint32_t byte_count;
    int16_t *samples = hda_stream_buffer(path->is_output, &byte_count);
    if (!samples) return;
    for (uint32_t sample = 0; sample < byte_count / sizeof(int16_t); sample++) samples[sample] = 0;
    int advanced = hda_stream_start(path) && hda_stream_wait_for_position(path, 1, HDA_SELF_TEST_TIMEOUT_MICROSECONDS);
    uint32_t position = hda_stream_read32(hda_stream_for(path->is_output), HDA_STREAM_POSITION);
    hda_stream_stop(path);
    serial_puts(path->is_output ? "[HDA] playback DMA " : "[HDA] capture DMA ");
    if (!advanced) {
        serial_puts("did not advance\n");
        return;
    }
    serial_puts("running, position=");
    serial_put_decimal(position);
    serial_puts("\n");
}
