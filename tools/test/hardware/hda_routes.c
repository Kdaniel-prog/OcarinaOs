/* Pin-sense injection for the driver's analog route selection. No physical codec required. */
#include <assert.h>
#include "drivers/audio/hda/hda_route.c"

static hda_widget_t pins[4];
static uint32_t present;

hda_widget_t *hda_widget(const hda_codec_t *codec, uint8_t node) {
    (void)codec;
    assert(node < 4);
    return &pins[node];
}

uint32_t hda_command(const hda_codec_t *codec, uint8_t node, uint32_t command) {
    (void)codec;
    assert(command == HDA_VERB_GET_PIN_SENSE << 8);
    return present & (1u << node) ? HDA_PIN_SENSE_PRESENT : 0;
}

void hda_set(const hda_codec_t *codec, uint8_t node, uint16_t verb, uint8_t payload) {
    (void)codec;
    (void)node;
    assert(verb == HDA_VERB_SET_PIN_SENSE && !payload);
}

static void check_routes(hda_codec_t *codec, int speakers, int microphone) {
    hda_outputs_choose(codec);
    assert(codec->paths[0].active == speakers);
    if (!speakers) assert(codec->paths[1].active);
    assert(hda_input_choose(codec) == &codec->paths[microphone]);
}

int main(void) {
    static hda_controller_t controller = { .interrupt_mode = PCI_INTERRUPT_MSI };
    static hda_codec_t codec = { .controller = &controller, .path_count = 4, .paths = {
        { .pin_node = 0, .default_device = HDA_DEVICE_SPEAKER, .is_output = 1, .connectivity = HDA_CONNECTIVITY_FIXED },
        { .pin_node = 1, .default_device = HDA_DEVICE_HEADPHONE, .is_output = 1 },
        { .pin_node = 2, .default_device = HDA_DEVICE_MICROPHONE, .connectivity = HDA_CONNECTIVITY_FIXED },
        { .pin_node = 3, .default_device = HDA_DEVICE_MICROPHONE }
    } };
    pins[1].pin_capabilities = pins[3].pin_capabilities = HDA_PIN_PRESENCE_DETECT | HDA_PIN_TRIGGER_REQUIRED;
    pins[1].capabilities = pins[3].capabilities = HDA_WIDGET_UNSOLICITED_CAPABLE;
    hda_routes_classify(&codec);
    assert(hda_jacks_sense(&codec, UINT64_MAX));
    check_routes(&codec, 1, 2);
    present = (1u << 1) | (1u << 3);
    assert(hda_jacks_sense(&codec, 1ull << 2));
    check_routes(&codec, 0, 2);
    assert(hda_jacks_sense(&codec, 1ull << 4));
    check_routes(&codec, 0, 3);
    assert(!hda_jacks_sense(&codec, UINT64_MAX));
    present = 0;
    assert(hda_jacks_sense(&codec, UINT64_MAX));
    check_routes(&codec, 1, 2);
    controller.interrupt_mode = PCI_INTERRUPT_NONE;
    hda_routes_classify(&codec);
    assert(!codec.paths[1].jack_detectable && !codec.paths[3].jack_detectable);
    return 0;
}
