/* kernel/drivers/camera/uvc/uvc_descriptors.c — UVC 1.0-1.5 class descriptors, bounds-checked like Linux uvc_parse_control (see docs/drivers/camera.md). */
#include "uvc.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"

#define DESCRIPTOR_CLASS_INTERFACE 0x24
#define VC_HEADER                  0x01
#define VC_PROCESSING_UNIT         0x05
#define VS_INPUT_HEADER            0x01
#define VS_FORMAT_UNCOMPRESSED     0x04
#define VS_FRAME_UNCOMPRESSED      0x05
#define VS_FORMAT_MJPEG            0x06
#define VS_FRAME_MJPEG             0x07
#define VC_HEADER_LENGTH           12
#define PROCESSING_UNIT_LENGTH     8
#define INPUT_HEADER_LENGTH        13
#define FORMAT_UNCOMPRESSED_LENGTH 27
#define FORMAT_MJPEG_LENGTH        11
#define FRAME_LENGTH               26
#define CONTINUOUS_INTERVAL_VALUES 3
#define GUID_LENGTH                16
#define GUID_FOURCC_LENGTH         4
#define PROCESSING_CONTROL_BYTES   3

/* Uncompressed formats by the FOURCC that starts their GUID (the rest is the common MEDIASUBTYPE suffix). */
static const struct { char guid[GUID_FOURCC_LENGTH]; uint32_t fourcc; } uncompressed_formats[] = {
    { { 'Y', 'U', 'Y', '2' }, V4L2_PIX_FMT_YUYV },
    { { 'U', 'Y', 'V', 'Y' }, V4L2_PIX_FMT_UYVY },
    { { 'N', 'V', '1', '2' }, V4L2_PIX_FMT_NV12 },
};
static const uint8_t guid_suffix[GUID_LENGTH - GUID_FOURCC_LENGTH] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };

typedef struct {
    uvc_description_t *description;
    uint8_t interface_number;
    uint8_t alternate;
    uvc_format_t *format;            /* the format the next frame descriptors belong to */
    uint8_t frame_subtype;
    uint8_t header_found;            /* the control header named the streaming interface */
} parse_state_t;

static uint16_t read16(const uint8_t *bytes) { return (uint16_t)(bytes[0] | bytes[1] << 8); }
static uint32_t read32(const uint8_t *bytes) { return (uint32_t)read16(bytes) | (uint32_t)read16(bytes + 2) << 16; }

static void log_skipped(const char *what, uint8_t format_index, uint8_t frame_index) {
    serial_puts("[UVC] ");
    serial_puts(what);
    serial_puts(" (format ");
    serial_put_decimal(format_index);
    serial_puts(", frame ");
    serial_put_decimal(frame_index);
    serial_puts("), skipped\n");
}

static void control_descriptor(parse_state_t *state, const uint8_t *descriptor, uint8_t length) {
    uvc_description_t *description = state->description;
    uint8_t subtype = descriptor[2];
    if (subtype == VC_HEADER && length >= VC_HEADER_LENGTH + 1 && descriptor[11] && !state->header_found) {
        description->version = read16(descriptor + 3);
        description->streaming_interface = descriptor[12];
        state->header_found = 1;
    } else if (subtype == VC_PROCESSING_UNIT && length >= PROCESSING_UNIT_LENGTH && length >= PROCESSING_UNIT_LENGTH + descriptor[7]) {
        if (description->processing_unit) return;
        description->processing_unit = descriptor[3];
        for (uint8_t index = 0; index < descriptor[7] && index < PROCESSING_CONTROL_BYTES; index++)
            description->processing_controls |= (uint32_t)descriptor[8 + index] << (8 * index);
    }
}

static uint32_t uncompressed_fourcc(const uint8_t *guid) {
    if (!memory_equal(guid + GUID_FOURCC_LENGTH, guid_suffix, sizeof(guid_suffix))) return 0;
    for (uint32_t index = 0; index < sizeof(uncompressed_formats) / sizeof(uncompressed_formats[0]); index++)
        if (memory_equal(guid, uncompressed_formats[index].guid, GUID_FOURCC_LENGTH)) return uncompressed_formats[index].fourcc;
    return 0;
}

static void format_add(parse_state_t *state, const uint8_t *descriptor, uint32_t fourcc, uint8_t bits_per_pixel) {
    uvc_description_t *description = state->description;
    state->format = NULL;
    if (!fourcc) { log_skipped("unknown video format", descriptor[3], 0); return; }
    if (description->format_count == UVC_MAXIMUM_FORMATS) { log_skipped("too many formats", descriptor[3], 0); return; }
    uvc_format_t *format = &description->formats[description->format_count];
    memory_zero(format, sizeof(*format));
    format->index = descriptor[3];
    format->fourcc = fourcc;
    format->bits_per_pixel = bits_per_pixel;
    format->default_frame_index = descriptor[2] == VS_FORMAT_MJPEG ? descriptor[6] : descriptor[22];
    state->format = format;
    state->frame_subtype = descriptor[2] == VS_FORMAT_MJPEG ? VS_FRAME_MJPEG : VS_FRAME_UNCOMPRESSED;
    description->format_count++;
}

/* Linux uvc_parse_format: null intervals become 1, the default is clamped into the frame's range. */
static void frame_intervals(uvc_frame_t *frame, const uint8_t *values, uint8_t interval_type) {
    uint8_t count = interval_type ? interval_type : CONTINUOUS_INTERVAL_VALUES;
    if (count > UVC_MAXIMUM_INTERVALS) count = UVC_MAXIMUM_INTERVALS;
    for (uint8_t index = 0; index < count; index++) {
        uint32_t interval = read32(values + 4 * index);
        frame->intervals[index] = interval ? interval : 1;
    }
    frame->interval_count = interval_type ? count : 0;
    uint32_t lowest = frame->intervals[0];
    uint32_t highest = frame->intervals[interval_type ? count - 1 : 1];
    if (frame->default_interval < lowest) frame->default_interval = lowest;
    if (frame->default_interval > highest) frame->default_interval = highest;
}

static void frame_add(parse_state_t *state, const uint8_t *descriptor, uint8_t length) {
    uvc_format_t *format = state->format;
    if (!format || descriptor[2] != state->frame_subtype) return;
    uint8_t interval_type = descriptor[25];
    uint32_t values = interval_type ? interval_type : CONTINUOUS_INTERVAL_VALUES;
    if (length < FRAME_LENGTH + 4 * values) { log_skipped("truncated frame descriptor", format->index, descriptor[3]); return; }
    uint16_t width = read16(descriptor + 5), height = read16(descriptor + 7);
    if (!width || !height) { log_skipped("frame without a size", format->index, descriptor[3]); return; }
    if (format->frame_count == UVC_MAXIMUM_FRAMES) { log_skipped("too many frames", format->index, descriptor[3]); return; }
    uvc_frame_t *frame = &format->frames[format->frame_count++];
    memory_zero(frame, sizeof(*frame));
    frame->index = descriptor[3];
    frame->width = width;
    frame->height = height;
    frame->maximum_frame_bytes = format->bits_per_pixel ? (uint32_t)width * height * format->bits_per_pixel / 8 : read32(descriptor + 17);
    frame->default_interval = read32(descriptor + 21);
    frame_intervals(frame, descriptor + FRAME_LENGTH, interval_type);
}

static void streaming_descriptor(parse_state_t *state, const uint8_t *descriptor, uint8_t length) {
    switch (descriptor[2]) {
    case VS_INPUT_HEADER:
        if (length >= INPUT_HEADER_LENGTH) state->description->endpoint_address = descriptor[6];
        break;
    case VS_FORMAT_UNCOMPRESSED:
        if (length >= FORMAT_UNCOMPRESSED_LENGTH) format_add(state, descriptor, uncompressed_fourcc(descriptor + 5), descriptor[21]);
        else state->format = NULL;
        break;
    case VS_FORMAT_MJPEG:
        if (length >= FORMAT_MJPEG_LENGTH) format_add(state, descriptor, V4L2_PIX_FMT_MJPEG, 0);
        else state->format = NULL;
        break;
    case VS_FRAME_UNCOMPRESSED:
    case VS_FRAME_MJPEG:
        if (length >= FRAME_LENGTH) frame_add(state, descriptor, length);
        break;
    default:
        break;
    }
}

/* One class-specific descriptor of the control interface or, once the header named it, the streaming interface. */
static void class_descriptor(parse_state_t *state, const uint8_t *descriptor, uint8_t length) {
    if (state->alternate != 0 || length < 3) return;
    if (state->interface_number == state->description->control_interface) control_descriptor(state, descriptor, length);
    else if (state->header_found && state->interface_number == state->description->streaming_interface)
        streaming_descriptor(state, descriptor, length);
}

/* A malformed descriptor ends the walk, like the end of the configuration. */
static void descriptors_walk(const usb_descriptor_range_t *configuration, parse_state_t *state) {
    uint32_t offset = 0;
    const uint8_t *descriptor;
    while ((descriptor = usb_descriptor_next(configuration, &offset))) {
        uint8_t length = descriptor[0];
        if (descriptor[1] == USB_DESCRIPTOR_INTERFACE && length >= sizeof(usb_interface_descriptor_t)) {
            state->interface_number = descriptor[2];
            state->alternate = descriptor[3];
        } else if (descriptor[1] == DESCRIPTOR_CLASS_INTERFACE) {
            class_descriptor(state, descriptor, length);
        }
    }
}

/* Formats left without a frame are dropped, like Linux does with formats it cannot stream. */
static void formats_compact(uvc_description_t *description) {
    uint8_t kept = 0;
    for (uint8_t index = 0; index < description->format_count; index++) {
        if (!description->formats[index].frame_count) { log_skipped("format without frames", description->formats[index].index, 0); continue; }
        if (kept != index) description->formats[kept] = description->formats[index];
        kept++;
    }
    description->format_count = kept;
}

/* A bulk endpoint in alternate setting 0, else the isochronous one of every other alternate setting (Linux uvc_video_init). */
static void endpoints_find(const usb_descriptor_range_t *configuration, uvc_description_t *description) {
    usb_descriptor_range_t range;
    if (usb_alternate_setting_find(configuration, description->streaming_interface, 0, &range) == 0
        && usb_alternate_setting_endpoint(&range, USB_TRANSFER_TYPE_BULK, 1, &description->bulk_endpoint) == 0
        && description->bulk_endpoint.descriptor.endpoint_address == description->endpoint_address) {
        description->bulk = 1;
        return;
    }
    uint32_t offset = 0;
    while (description->alternate_count < UVC_MAXIMUM_ALTERNATES && usb_alternate_setting_next(configuration, &offset, &range) == 0) {
        const usb_interface_descriptor_t *interface = (const usb_interface_descriptor_t *)range.start;
        uvc_alternate_t *slot = &description->alternates[description->alternate_count];
        if (interface->interface_number != description->streaming_interface || interface->alternate_setting == 0) continue;
        if (usb_alternate_setting_endpoint(&range, USB_TRANSFER_TYPE_ISOCHRONOUS, 1, &slot->endpoint) != 0) continue;
        if (slot->endpoint.descriptor.endpoint_address != description->endpoint_address) continue;
        slot->alternate_setting = interface->alternate_setting;
        description->alternate_count++;
    }
}

int uvc_description_parse(const usb_descriptor_range_t *configuration, uint8_t control_interface, uvc_description_t *description) {
    memory_zero(description, sizeof(*description));
    description->control_interface = control_interface;
    parse_state_t state = { description, 0xFF, 0, NULL, 0, 0 };
    if (!configuration->start) return -1;
    descriptors_walk(configuration, &state);
    formats_compact(description);
    if (!state.header_found || !description->endpoint_address || !description->format_count) return -1;
    endpoints_find(configuration, description);
    return description->bulk || description->alternate_count ? 0 : -1;
}

const uvc_format_t *uvc_format_find(const uvc_description_t *description, uint32_t fourcc) {
    for (uint8_t index = 0; index < description->format_count; index++)
        if (description->formats[index].fourcc == fourcc) return &description->formats[index];
    return NULL;
}

const uvc_frame_t *uvc_frame_find(const uvc_format_t *format, uint8_t frame_index) {
    for (uint8_t index = 0; index < format->frame_count; index++)
        if (format->frames[index].index == frame_index) return &format->frames[index];
    return NULL;
}
