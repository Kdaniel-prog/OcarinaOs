/* tools/fuzz/fuzz_usb_descriptors.c — libFuzzer target: a configuration descriptor through the USB Audio, UVC and shared walkers. */
#include "drivers/audio/usb/usb_audio.h"
#include "drivers/camera/uvc/uvc.h"

#define INTERFACE_NUMBERS 4

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > UINT16_MAX) return 0;
    usb_descriptor_range_t configuration = { data, (uint16_t)size, XHCI_SPEED_HIGH };
    static usb_audio_topology_t topology;
    static uvc_description_t description;
    for (uint8_t interface = 0; interface < INTERFACE_NUMBERS; interface++) {
        usb_audio_topology_parse(&topology, &configuration, interface);
        uvc_description_parse(&configuration, interface, &description);
    }
    return 0;
}
