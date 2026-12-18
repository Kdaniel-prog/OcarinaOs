/* kernel/drivers/audio/hda/hda.c — Intel HDA: every controller and codec, one card per codec (analog first), controller reset, interrupt-driven CORB/RIRB verbs with unsolicited responses, widget graph walk, period-interrupt BDL streams (see docs/drivers/audio.md). */
#include "hda.h"
#include "hda_internal.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/cpu/poll.h"
#include "mm/physical/dma.h"
#include "mm/heap/heap.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"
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
#define HDA_RESPONSE_UNSOLICITED          (1u << 4)    /* RIRB entry extended word: bit 4 unsolicited, bits 3:0 codec address */
#define HDA_RESPONSE_CODEC_MASK           0xF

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

#define HDA_FUNCTION_TYPE_AUDIO           0x01
#define HDA_FUNCTION_TYPE_MASK            0xFF
#define HDA_WIDGET_TYPE_SHIFT             20
#define HDA_WIDGET_TYPE_MASK              0xF
#define HDA_WIDGET_AMPLIFIER_OVERRIDE     (1u << 3)
#define HDA_WIDGET_CONNECTION_LIST        (1u << 8)
#define HDA_WIDGET_DIGITAL                (1u << 9)
#define HDA_PIN_OUTPUT_CAPABLE            (1u << 4)
#define HDA_PIN_INPUT_CAPABLE             (1u << 5)
#define HDA_PIN_HDMI_CAPABLE              (1u << 7)
#define HDA_PIN_DISPLAY_PORT_CAPABLE      (1u << 24)
#define HDA_CONNECTION_LONG_FORM          0x80
#define HDA_CONNECTION_LENGTH_MASK        0x7F
#define HDA_NODE_LIMIT                    256   /* verbs carry an 8-bit node ID */
#define HDA_CONTROLLER_MAXIMUM            4

#define HDA_RESET_TIMEOUT_MICROSECONDS    100000
#define HDA_CODEC_WAKE_MICROSECONDS       1000
#define HDA_RING_TIMEOUT_MICROSECONDS     10000
#define HDA_VERB_TIMEOUT_MICROSECONDS     100000
#define HDA_SELF_TEST_TIMEOUT_TICKS       (2 * SYSTEM_TIMER_TICKS_PER_SECOND)
#define HDA_VERB_TIMEOUT_TICKS            (SYSTEM_TIMER_TICKS_PER_SECOND / 10 + 1)

typedef struct {
    uint32_t response;
    uint32_t response_extended;
} hda_response_t;

typedef struct {
    uint64_t address;
    uint32_t length;
    uint32_t interrupt_on_completion;
} hda_bdl_entry_t;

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

/* ── Verbs and responses ──────────────────────────────────────────────── */

static int hda_rirb_pending(void *context) {
    const hda_controller_t *controller = context;
    return (hda_read16(controller, HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK) != controller->rirb_read_pointer;
}

static int hda_unsolicited_record(hda_controller_t *controller, uint8_t address, uint32_t response) {
    hda_codec_t *codec = address < HDA_CODEC_MAXIMUM ? controller->codec_by_address[address] : NULL;
    if (!codec) return 0;
    __atomic_or_fetch(&codec->unsolicited_tags, 1ull << (response >> HDA_UNSOLICITED_TAG_SHIFT), __ATOMIC_RELEASE);
    return 1;
}

/* Takes every RIRB entry up to the write pointer: unsolicited ones go to their codec, a solicited one answers the verb in
   flight if it comes from that verb's codec (others are late answers to timed-out verbs). Returns 1 when an unsolicited one came. */
static int hda_rirb_drain(hda_controller_t *controller) {
    volatile hda_response_t *rirb = (volatile hda_response_t *)((uint8_t *)controller->ring_page.virtual_address + HDA_RIRB_PAGE_OFFSET);
    uint16_t write_pointer = hda_read16(controller, HDA_RIRB_WRITE_POINTER) & HDA_RING_POINTER_MASK;
    int unsolicited = 0;
    hda_write8(controller, HDA_RIRB_STATUS, HDA_RIRB_RESPONSE_INTERRUPT | HDA_RIRB_OVERRUN);
    while (controller->rirb_read_pointer != write_pointer) {
        controller->rirb_read_pointer = (uint16_t)((controller->rirb_read_pointer + 1) % controller->rirb_entries);
        uint32_t response = rirb[controller->rirb_read_pointer].response;
        uint32_t extended = rirb[controller->rirb_read_pointer].response_extended;
        uint8_t address = (uint8_t)(extended & HDA_RESPONSE_CODEC_MASK);
        if (extended & HDA_RESPONSE_UNSOLICITED) {
            unsolicited |= hda_unsolicited_record(controller, address, response);
        } else if (controller->verb_in_flight && !controller->response_ready && address == controller->verb_codec) {
            controller->response = response;
            controller->response_ready = 1;
        }
    }
    return unsolicited;
}

/* The sound service hook (hda_service) handles jack events in thread context, where verbs may sleep. */
static void hda_unsolicited_signal(hda_controller_t *controller) {
    __atomic_store_n(&controller->unread_responses, 1, __ATOMIC_SEQ_CST);
    sound_card_interrupt();
}

static int hda_rirb_wait(hda_controller_t *controller, uint64_t deadline) {
    if (controller->interrupt_mode != PCI_INTERRUPT_NONE)
        return wait_queue_wait_timeout(&controller->verb_wait_queue, hda_rirb_pending, controller, deadline);
    return POLL_UNTIL(hda_rirb_pending(controller), HDA_VERB_TIMEOUT_MICROSECONDS);
}

/* Sends one verb through the CORB and sleeps until its response (or polls without an interrupt); the caller holds the controller lock. */
static uint32_t hda_command_locked(hda_controller_t *controller, uint32_t verb) {
    uint32_t *corb = (uint32_t *)controller->ring_page.virtual_address;
    int unsolicited = hda_rirb_drain(controller);
    controller->response_ready = 0;
    controller->verb_codec = (uint8_t)(verb >> 28);
    __atomic_store_n(&controller->verb_in_flight, 1, __ATOMIC_SEQ_CST);
    controller->corb_write_pointer = (uint16_t)((controller->corb_write_pointer + 1) % controller->corb_entries);
    corb[controller->corb_write_pointer] = verb;
    dma_memory_barrier();
    hda_write16(controller, HDA_CORB_WRITE_POINTER, controller->corb_write_pointer);
    uint64_t deadline = tick_count + HDA_VERB_TIMEOUT_TICKS;
    while (!controller->response_ready && hda_rirb_wait(controller, deadline)) unsolicited |= hda_rirb_drain(controller);
    // Cleared before the last look at the RIRB: an entry after it raises an interrupt that sees no verb in flight.
    __atomic_store_n(&controller->verb_in_flight, 0, __ATOMIC_SEQ_CST);
    if (unsolicited || hda_rirb_pending(controller)) hda_unsolicited_signal(controller);
    return controller->response_ready ? controller->response : 0;
}

static uint32_t hda_codec_verb(const hda_codec_t *codec, uint8_t node, uint32_t verb_and_payload) {
    return ((uint32_t)codec->address << 28) | ((uint32_t)node << 20) | (verb_and_payload & 0xFFFFF);
}

uint32_t hda_command(const hda_codec_t *codec, uint8_t node, uint32_t verb_and_payload) {
    hda_controller_t *controller = codec->controller;
    sleep_lock_acquire(&controller->lock);
    uint32_t response = controller->suspended || codec->lost ? 0 : hda_command_locked(controller, hda_codec_verb(codec, node, verb_and_payload));
    sleep_lock_release(&controller->lock);
    return response;
}

static uint32_t hda_get_parameter(const hda_codec_t *codec, uint8_t node, uint8_t parameter) {
    return hda_command(codec, node, ((uint32_t)HDA_VERB_GET_PARAMETER << 8) | parameter);
}

void hda_set(const hda_codec_t *codec, uint8_t node, uint16_t verb, uint8_t payload) {
    hda_command(codec, node, ((uint32_t)verb << 8) | payload);
}

void hda_set_wide(const hda_codec_t *codec, uint8_t node, uint8_t verb, uint16_t payload) {
    hda_command(codec, node, ((uint32_t)verb << 16) | payload);
}

/* INTCTL is shared by every stream of the controller, so its read-modify-write runs under the controller lock. */
static void hda_stream_interrupt_enable(hda_controller_t *controller, const hda_stream_t *stream, int enabled) {
    sleep_lock_acquire(&controller->lock);
    uint32_t control = hda_read32(controller, HDA_INTERRUPT_CONTROL);
    control = enabled ? control | (1u << stream->interrupt_bit) : control & ~(1u << stream->interrupt_bit);
    if (!controller->suspended) hda_write32(controller, HDA_INTERRUPT_CONTROL, control);
    sleep_lock_release(&controller->lock);
}

/* ── Controller ───────────────────────────────────────────────────────── */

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

/* Programs the CORB and RIRB into the controller's ring page; runs after every controller reset. */
static int hda_setup_rings(hda_controller_t *controller) {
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

/* Linux azx_shutdown and azx_enter_link_reset: no interrupts, no command or response ring, every stream stopped. */
static void hda_link_reset(hda_controller_t *controller) {
    hda_write32(controller, HDA_INTERRUPT_CONTROL, 0);
    hda_write8(controller, HDA_CORB_CONTROL, 0);
    hda_write8(controller, HDA_RIRB_CONTROL, 0);
    hda_write32(controller, HDA_GLOBAL_CONTROL, hda_read32(controller, HDA_GLOBAL_CONTROL) & ~HDA_GLOBAL_CONTROL_RUNNING);
}

static int hda_reset_controller(hda_controller_t *controller) {
    hda_link_reset(controller);
    if (!POLL_UNTIL(!(hda_read32(controller, HDA_GLOBAL_CONTROL) & HDA_GLOBAL_CONTROL_RUNNING), HDA_RESET_TIMEOUT_MICROSECONDS)) return 0;
    hda_write32(controller, HDA_GLOBAL_CONTROL, hda_read32(controller, HDA_GLOBAL_CONTROL) | HDA_GLOBAL_CONTROL_RUNNING);
    if (!POLL_UNTIL(hda_read32(controller, HDA_GLOBAL_CONTROL) & HDA_GLOBAL_CONTROL_RUNNING, HDA_RESET_TIMEOUT_MICROSECONDS)) return 0;
    poll_delay_microseconds(HDA_CODEC_WAKE_MICROSECONDS);
    hda_write32(controller, HDA_INTERRUPT_CONTROL, 0);
    return POLL_UNTIL(hda_read16(controller, HDA_STATE_CHANGE_STATUS) & HDA_CODEC_MASK, HDA_RESET_TIMEOUT_MICROSECONDS);
}

static void hda_interrupts_enable(hda_controller_t *controller) {
    if (controller->interrupt_mode != PCI_INTERRUPT_NONE)
        hda_write32(controller, HDA_INTERRUPT_CONTROL, HDA_INTERRUPT_GLOBAL_ENABLE | HDA_INTERRUPT_CONTROLLER);
}

/* ── Widget graph ─────────────────────────────────────────────────────── */

hda_widget_t *hda_widget(const hda_codec_t *codec, uint8_t node) {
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

static int hda_read_widgets(hda_codec_t *codec) {
    uint32_t node_count = hda_get_parameter(codec, codec->function_group, HDA_PARAMETER_NODE_COUNT);
    codec->first_widget_node = (uint8_t)(node_count >> 16);
    codec->widget_count = (uint8_t)node_count;
    if ((uint32_t)codec->first_widget_node + codec->widget_count > HDA_NODE_LIMIT)
        codec->widget_count = (uint8_t)(HDA_NODE_LIMIT - codec->first_widget_node);
    codec->widgets = (hda_widget_t *)kmalloc(sizeof(hda_widget_t) * codec->widget_count);
    if (!codec->widgets) return 0;
    uint32_t default_input_amplifier = hda_get_parameter(codec, codec->function_group, HDA_PARAMETER_INPUT_AMPLIFIER);
    uint32_t default_output_amplifier = hda_get_parameter(codec, codec->function_group, HDA_PARAMETER_OUTPUT_AMPLIFIER);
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

static uint8_t hda_pin_device(const hda_widget_t *pin) {
    return (uint8_t)((pin->configuration_default >> HDA_CONFIGURATION_DEVICE_SHIFT) & HDA_CONFIGURATION_DEVICE_MASK);
}

/* Default devices CD, line in, AUX, microphone, telephony, S/PDIF in and digital other in are inputs. */
static int hda_device_is_input(uint8_t device) {
    return device == HDA_DEVICE_CD || (device >= HDA_DEVICE_LINE_IN && device <= HDA_DEVICE_DIGITAL_OTHER_IN);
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
    path->default_device = hda_pin_device(pin);
    path->connectivity = (uint8_t)(pin->configuration_default >> HDA_CONFIGURATION_CONNECTIVITY_SHIFT);
    path->is_digital = (uint8_t)hda_pin_digital(pin);
    codec->paths[codec->path_count++] = *path;
}

/* One path per pin, in the direction its default device names (Linux snd_hda_parse_pin_defcfg), so jack tags name pins. */
static void hda_discover_paths(hda_codec_t *codec) {
    for (uint8_t pin_index = 0; pin_index < codec->widget_count; pin_index++) {
        const hda_widget_t *pin = &codec->widgets[pin_index];
        int can_output = hda_pin_usable(pin, HDA_PIN_OUTPUT_CAPABLE), can_input = hda_pin_usable(pin, HDA_PIN_INPUT_CAPABLE);
        if (can_output && (!can_input || !hda_device_is_input(hda_pin_device(pin)))) {
            hda_path_t path = { .is_output = 1, .node_count = 1, .nodes = { pin->node } };
            if (hda_path_extend(codec, &path, 0)) hda_add_path(codec, &path, pin);
            continue;
        }
        if (!can_input) continue;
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
    if (!card->has_direction[direction] || codec->lost || codec->controller->suspended || periods > SOUND_PERIODS_MAXIMUM) return -1;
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
    hda_converters_bind(codec, direction, format);
    hda_stream_interrupt_enable(codec->controller, stream, 1);
    stream->setup = *setup;
    stream->prepared = 1;
    return 0;
}

static void hda_stream_start(sound_card_t *card, int direction) {
    hda_stream_t *stream = hda_stream_of(card, direction);
    stream->running = 1;
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream) | HDA_STREAM_CONTROL_RUN);
}

/* Clearing RUN pauses the DMA engine; LPIB keeps its value, so a later RUN resumes where it stopped. */
static void hda_stream_stop(sound_card_t *card, int direction) {
    hda_stream_t *stream = hda_stream_of(card, direction);
    stream->running = 0;
    hda_stream_write32(stream, HDA_STREAM_CONTROL, hda_stream_idle_control(stream));
    POLL_UNTIL(!(hda_stream_read32(stream, HDA_STREAM_CONTROL) & HDA_STREAM_CONTROL_RUN), HDA_RING_TIMEOUT_MICROSECONDS);
}

static uint32_t hda_stream_position(sound_card_t *card, int direction) {
    const hda_stream_t *stream = hda_stream_of(card, direction);
    return stream->buffer_bytes ? hda_stream_read32(stream, HDA_STREAM_POSITION) % stream->buffer_bytes : 0;
}

static void hda_stream_close(sound_card_t *card, int direction) {
    hda_codec_t *codec = card->driver_data;
    codec->streams[direction].prepared = 0;
    hda_stream_interrupt_enable(codec->controller, &codec->streams[direction], 0);
    hda_converters_bind(codec, direction, 0);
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

/* RIRB responses wake the verb waiter; one that no verb waits for is unsolicited and goes to the service hook. */
static void hda_interrupt(void *context) {
    hda_controller_t *controller = context;
    uint32_t status = hda_read32(controller, HDA_INTERRUPT_STATUS);
    int service = 0;
    if (status & HDA_INTERRUPT_CONTROLLER) {
        hda_write8(controller, HDA_RIRB_STATUS, HDA_RIRB_RESPONSE_INTERRUPT | HDA_RIRB_OVERRUN);
        wait_queue_wake_all(&controller->verb_wait_queue);
        if (!__atomic_load_n(&controller->verb_in_flight, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&controller->unread_responses, 1, __ATOMIC_SEQ_CST);
            service = 1;
        }
    }
    for (int slot = 0; slot < controller->codec_count; slot++) service |= hda_codec_interrupt(controller->codecs[slot], status);
    if (service) sound_card_interrupt();
}

/* ── Jack events ──────────────────────────────────────────────────────── */

/* Another registered codec of the controller still has jack events: its hook runs in the next service pass. */
static int hda_controller_events_left(const hda_controller_t *controller) {
    for (int slot = 0; slot < controller->codec_count; slot++)
        if (controller->codecs[slot]->registered && __atomic_load_n(&controller->codecs[slot]->unsolicited_tags, __ATOMIC_ACQUIRE)) return 1;
    return 0;
}

/* Sound service hook, under the card lock: parse unread RIRB entries, then re-sense the jacks named by this codec's tags. */
static void hda_service(sound_card_t *card) {
    hda_codec_t *codec = card->driver_data;
    hda_controller_t *controller = codec->controller;
    if (!__atomic_load_n(&controller->unread_responses, __ATOMIC_SEQ_CST) && !__atomic_load_n(&codec->unsolicited_tags, __ATOMIC_ACQUIRE)) return;
    sleep_lock_acquire(&controller->lock);
    uint64_t tags = 0;
    if (!controller->suspended) {   // a resume senses every jack anyway
        if (__atomic_exchange_n(&controller->unread_responses, 0, __ATOMIC_SEQ_CST)) hda_rirb_drain(controller);
        tags = __atomic_exchange_n(&codec->unsolicited_tags, 0, __ATOMIC_ACQ_REL);
    }
    int events_left = hda_controller_events_left(controller);
    sleep_lock_release(&controller->lock);
    if (events_left) sound_card_interrupt();
    if (!tags || !hda_jacks_sense(codec, tags)) return;
    hda_routes_apply(codec);
    hda_jack_controls_update(codec);
    hda_route_log(codec);
}

/* ── Sound card glue ──────────────────────────────────────────────────── */

static const sound_card_operations_t hda_card_operations = {
    .stream_prepare = hda_stream_prepare,
    .stream_start = hda_stream_start,
    .stream_stop = hda_stream_stop,
    .stream_position = hda_stream_position,
    .stream_close = hda_stream_close,
    .service = hda_service,
    .control_apply = hda_control_apply,
};

/* Boot self-test: runs the stream on silence until LPIB advances (2 s at most, checked once per tick). */
static void hda_stream_self_test(hda_codec_t *codec, int direction) {
    dma_buffer_t buffer;
    if (!dma_allocate(HDA_SELF_TEST_PERIODS, codec->controller->dma_limit, &buffer)) return;
    hda_zero(buffer.virtual_address, HDA_SELF_TEST_PERIODS * HDA_SELF_TEST_PERIOD_BYTES);
    sound_stream_setup_t setup = { .rate = 48000, .channels = SOUND_CHANNELS, .frame_bytes = SOUND_FRAME_BYTES,
                                   .buffer_physical = buffer.physical_address,
                                   .buffer_bytes = HDA_SELF_TEST_PERIODS * HDA_SELF_TEST_PERIOD_BYTES, .period_bytes = HDA_SELF_TEST_PERIOD_BYTES };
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

/* Jacks report changes from here on; their state is read once now, so nothing between the two is lost. */
static void hda_codec_routes_start(hda_codec_t *codec) {
    hda_jacks_enable(codec);
    hda_jacks_sense(codec, HDA_ALL_TAGS);
    hda_routes_apply(codec);
    hda_jack_controls_update(codec);
}

static void hda_card_register(hda_codec_t *codec) {
    sound_card_t *card = &codec->card;
    card->driver = "HDA-Intel";
    card->name = codec->digital_only ? "HDA Intel HDMI" : "HDA Intel";
    card->long_name = codec->digital_only ? "Intel High Definition Audio, HDMI/DisplayPort" : "Intel High Definition Audio";
    card->mixer_name = "HDA codec";
    card->operations = &hda_card_operations;
    card->driver_data = codec;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        sound_capabilities_set_stereo(&card->capabilities[direction], SOUND_RATE_44100 | SOUND_RATE_48000);
    card->dma_limit = codec->controller->dma_limit;
    card->can_pause = 1;
    card->parent = codec->controller->device;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        card->has_direction[direction] = codec->streams[direction].registers && hda_preferred_path(codec, direction == SOUND_DIRECTION_PLAYBACK);
    hda_routes_classify(codec);
    hda_controls_add(codec);
    hda_codec_routes_start(codec);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (card->has_direction[direction]) hda_stream_self_test(codec, direction);
    if (sound_card_register(card) != 0) {
        serial_puts("[HDA] /dev/snd registration failed\n");
        return;
    }
    codec->registered = 1;
    hda_route_log(codec);
    sound_card_interrupt();   // jack events that came before registration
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
    codec->function_group = hda_find_audio_function_group(codec);
    if (!codec->function_group || !hda_read_widgets(codec)) {
        serial_puts("[HDA] no audio function group\n");
        hda_codec_release(codec);
        return;
    }
    hda_set(codec, codec->function_group, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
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
    controller->codec_by_address[address] = codec;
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
    if (dma_allocate(1, controller->dma_limit, &controller->ring_page)) {
        if (hda_reset_controller(controller) && hda_setup_rings(controller)) return controller;
        dma_free(controller->ring_page.physical_address, 1);
    }
    serial_puts("[HDA] controller reset failed\n");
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
    hda_interrupts_enable(controller);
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

static void hda_shutdown(device_t *device) {
    hda_link_reset(device->driver_data);
}

/* ── System sleep: the card locks stay held from suspend to resume, so no PCM call or service pass touches the hardware ── */

static void hda_cards_lock(const hda_controller_t *controller, int lock) {
    for (int slot = 0; slot < controller->codec_count; slot++) {
        if (!controller->codecs[slot]->registered) continue;
        if (lock) sleep_lock_acquire(&controller->codecs[slot]->card.lock);
        else sleep_lock_release(&controller->codecs[slot]->card.lock);
    }
}

static int hda_suspend(device_t *device) {
    hda_controller_t *controller = device->driver_data;
    hda_cards_lock(controller, 1);
    for (int slot = 0; slot < controller->codec_count; slot++)
        for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
            if (controller->codecs[slot]->streams[direction].registers) hda_stream_reset(&controller->codecs[slot]->streams[direction]);
    sleep_lock_acquire(&controller->lock);
    hda_link_reset(controller);
    controller->suspended = 1;
    sleep_lock_release(&controller->lock);
    return 0;
}

/* Linux hda_codec_runtime_resume: the codec lost its widget state; routes, volumes and jacks are programmed again. */
static void hda_codec_resume(hda_codec_t *codec, uint16_t present_codecs) {
    codec->lost = !(present_codecs & (1u << codec->address));
    if (codec->lost) {
        serial_puts("[HDA] codec did not come back after resume\n");
        return;
    }
    hda_set(codec, codec->function_group, HDA_VERB_SET_POWER_STATE, HDA_POWER_STATE_D0);
    if (!codec->registered) return;
    hda_codec_routes_start(codec);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        hda_stream_t *stream = &codec->streams[direction];
        if (!stream->prepared) continue;
        sound_stream_setup_t setup = stream->setup;
        if (hda_stream_prepare(&codec->card, direction, &setup) == 0 && stream->running) hda_stream_start(&codec->card, direction);
    }
}

static int hda_resume(device_t *device) {
    hda_controller_t *controller = device->driver_data;
    sleep_lock_acquire(&controller->lock);
    int ready = hda_reset_controller(controller) && hda_setup_rings(controller);
    controller->suspended = !ready;
    if (ready) hda_interrupts_enable(controller);
    sleep_lock_release(&controller->lock);
    uint16_t present_codecs = ready ? hda_read16(controller, HDA_STATE_CHANGE_STATUS) & HDA_CODEC_MASK : 0;
    for (int slot = 0; slot < controller->codec_count; slot++) hda_codec_resume(controller->codecs[slot], present_codecs);
    hda_cards_lock(controller, 0);
    if (!ready) serial_puts("[HDA] controller reset failed after resume\n");
    return ready ? 0 : -EIO;
}

static const device_power_operations_t hda_power = { .suspend = hda_suspend, .resume = hda_resume };

static const pci_device_id_t hda_identifiers[] = { PCI_CLASS_ENTRY(HDA_PCI_CLASS_MULTIMEDIA, HDA_PCI_SUBCLASS_AUDIO), PCI_TABLE_END };
static device_driver_t hda_driver = {
    .name = "snd_hda_intel", .bus = &pci_bus_type, .identifiers = hda_identifiers, .probe = hda_controller_probe, .shutdown = hda_shutdown,
    .power = &hda_power,
};

/* Every controller and codec first, then analog cards before HDMI-only ones, so card 0 is the jack even beside a GPU. */
void hda_initialize(void) {
    driver_register(&hda_driver);
    hda_register_cards(0);
    hda_register_cards(1);
}
