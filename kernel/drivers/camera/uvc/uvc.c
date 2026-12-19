/* kernel/drivers/camera/uvc/uvc.c — USB Video Class driver: probe, class requests, processing-unit controls, unplug (see docs/drivers/camera.md). */
#include "uvc.h"
#include "uvc_driver.h"
#include "lib/memory.h"
#include "lib/text/text.h"
#include "mm/heap/heap.h"
#include "mm/physical/dma.h"

#define USB_CLASS_VIDEO          0x0E
#define VIDEO_SUBCLASS_CONTROL   1
#define REQUEST_PAGE_BYTES       4096u
#define CONTROL_INFO_GET         0x01
#define CONTROL_INFO_SET         0x02
#define CONTROL_VALUE_MAXIMUM    2      /* bytes of the largest mapped control */

/* A processing-unit control and its V4L2 control, like Linux uvc_ctrl.c's uvc_ctrl_mappings. */
typedef struct uvc_control_mapping {
    uint32_t id;
    const char *name;
    uint8_t  bit;                   /* in the processing unit's bmControls */
    uint8_t  selector;
    uint8_t  size;                  /* bytes; 1 is a boolean */
    uint8_t  is_signed;
} uvc_control_mapping_t;

/* Sorted by V4L2 id, as video_control_t lists must be. */
static const uvc_control_mapping_t processing_mappings[] = {
    { V4L2_CID_BRIGHTNESS, "Brightness", 0, 0x02, 2, 1 },
    { V4L2_CID_CONTRAST, "Contrast", 1, 0x03, 2, 0 },
    { V4L2_CID_SATURATION, "Saturation", 3, 0x07, 2, 0 },
    { V4L2_CID_HUE, "Hue", 2, 0x06, 2, 1 },
    { V4L2_CID_AUTO_WHITE_BALANCE, "White Balance, Automatic", 12, 0x0B, 1, 0 },
    { V4L2_CID_GAMMA, "Gamma", 5, 0x09, 2, 0 },
    { V4L2_CID_GAIN, "Gain", 9, 0x04, 2, 0 },
    { V4L2_CID_HUE_AUTO, "Hue, Automatic", 11, 0x10, 1, 0 },
    { V4L2_CID_WHITE_BALANCE_TEMPERATURE, "White Balance Temperature", 6, 0x0A, 2, 0 },
    { V4L2_CID_SHARPNESS, "Sharpness", 4, 0x08, 2, 0 },
    { V4L2_CID_BACKLIGHT_COMPENSATION, "Backlight Compensation", 8, 0x01, 2, 0 },
};
_Static_assert(sizeof(processing_mappings) / sizeof(processing_mappings[0]) == UVC_MAXIMUM_CONTROLS, "one slot per mapping");

static uvc_camera_t *camera_of(video_device_t *video) { return (uvc_camera_t *)video; }

int uvc_request(uvc_camera_t *camera, const usb_control_request_t *request) {
    if (request->length > REQUEST_PAGE_BYTES) return -1;
    return usb_control_transfer_buffer(camera->usb, request, camera->request_physical);
}

/* ── Controls ──────────────────────────────────────────────────────────── */

static usb_control_request_t control_request(const uvc_camera_t *camera, const uvc_control_mapping_t *mapping, uint8_t request) {
    return (usb_control_request_t){ request == UVC_SET_CURRENT ? UVC_REQUEST_SET : UVC_REQUEST_GET, request, (uint16_t)(mapping->selector << 8),
                                    (uint16_t)(camera->description.processing_unit << 8 | camera->description.control_interface),
                                    request == UVC_GET_INFO ? 1 : mapping->size };
}

/* GET_CUR, GET_MIN and the like: 0 with the value sign-extended when the control is signed, or -EIO. */
static int control_read(uvc_camera_t *camera, const uvc_control_mapping_t *mapping, uint8_t request, int32_t *value) {
    usb_control_request_t transfer = control_request(camera, mapping, request);
    if (uvc_request(camera, &transfer) != transfer.length) return -EIO;
    const uint8_t *bytes = camera->request_buffer;
    if (transfer.length == 1) *value = mapping->is_signed ? (int8_t)bytes[0] : bytes[0];
    else *value = mapping->is_signed ? (int16_t)(bytes[0] | bytes[1] << 8) : (uint16_t)(bytes[0] | bytes[1] << 8);
    return 0;
}

static int control_write(uvc_camera_t *camera, const uvc_control_mapping_t *mapping, int32_t value) {
    usb_control_request_t transfer = control_request(camera, mapping, UVC_SET_CURRENT);
    for (uint8_t index = 0; index < CONTROL_VALUE_MAXIMUM; index++) camera->request_buffer[index] = (uint8_t)(value >> (8 * index));
    return uvc_request(camera, &transfer) == transfer.length ? 0 : -EIO;
}

/* Linux uvc_ctrl_fill_query: the range from GET_MIN, GET_MAX, GET_RES and GET_DEF; booleans are 0..1. */
static int control_range(uvc_camera_t *camera, const uvc_control_mapping_t *mapping, video_control_t *control) {
    *control = (video_control_t){ 0 };
    if (control_read(camera, mapping, UVC_GET_DEFAULT, &control->default_value) != 0) return -1;
    if (mapping->size == 1) {
        control->type = V4L2_CTRL_TYPE_BOOLEAN;
        control->maximum = control->step = 1;
        control->default_value = control->default_value != 0;
        return 0;
    }
    control->type = V4L2_CTRL_TYPE_INTEGER;
    if (control_read(camera, mapping, UVC_GET_MINIMUM, &control->minimum) != 0
        || control_read(camera, mapping, UVC_GET_MAXIMUM, &control->maximum) != 0
        || control_read(camera, mapping, UVC_GET_RESOLUTION, &control->step) != 0) return -1;
    if (control->step <= 0) control->step = 1;
    return control->minimum <= control->maximum ? 0 : -1;
}

/* Every control the processing unit announces and answers for; the others stay hidden, like Linux. */
static void controls_create(uvc_camera_t *camera) {
    uint32_t count = 0;
    for (uint32_t index = 0; index < UVC_MAXIMUM_CONTROLS && camera->description.processing_unit; index++) {
        const uvc_control_mapping_t *mapping = &processing_mappings[index];
        video_control_t *control = &camera->controls[count];
        int32_t information;
        if (!(camera->description.processing_controls & (1u << mapping->bit))) continue;
        if (control_read(camera, mapping, UVC_GET_INFO, &information) != 0 || control_range(camera, mapping, control) != 0) continue;
        control->id = mapping->id;
        control->name = mapping->name;
        control->readable = (information & CONTROL_INFO_GET) != 0;
        control->writable = (information & CONTROL_INFO_SET) != 0;
        camera->control_mappings[count++] = mapping;
    }
    camera->video.controls = camera->controls;
    camera->video.control_count = count;
}

static int uvc_control_get(video_device_t *video, uint32_t control_index, int32_t *value) {
    uvc_camera_t *camera = camera_of(video);
    return control_read(camera, camera->control_mappings[control_index], UVC_GET_CURRENT, value);
}

static int uvc_control_set(video_device_t *video, uint32_t control_index, int32_t value) {
    uvc_camera_t *camera = camera_of(video);
    return control_write(camera, camera->control_mappings[control_index], value);
}

/* ── Probe and unplug ──────────────────────────────────────────────────── */

/* The last reference to the video device is gone: the USB device may be long freed. */
static void uvc_release(video_device_t *video) {
    uvc_camera_t *camera = camera_of(video);
    if (camera->request_buffer) dma_free(camera->request_physical, 1);
    kfree(camera);
}

static const video_device_operations_t uvc_operations = {
    .ioctl = uvc_format_ioctl, .frame_bytes = uvc_frame_bytes, .stream_start = uvc_stream_start, .stream_stop = uvc_stream_stop,
    .control_get = uvc_control_get, .control_set = uvc_control_set, .release = uvc_release,
};

/* Linux uvc_probe: the product string, else the IDs; the bus path names the port. */
static void names_fill(uvc_camera_t *camera, const usb_interface_t *interface) {
    usb_device_t *device = camera->usb;
    video_device_t *video = &camera->video;
    if (usb_string_read(device, device->descriptor.product_index, video->card, sizeof(video->card)) != 0 || !video->card[0]) {
        text_t card = TEXT_INITIALIZER(video->card);
        text_append(&card, "UVC Camera (");
        text_append_hex_short(&card, device->descriptor.vendor_id, 0);
        text_append(&card, ":");
        text_append_hex_short(&card, device->descriptor.product_id, 0);
        text_append(&card, ")");
    }
    text_t bus_information = TEXT_INITIALIZER(video->bus_info);
    text_append(&bus_information, "usb-");
    text_append(&bus_information, device->device.name);
    text_t input = TEXT_INITIALIZER(video->input_name);
    text_append(&input, "Camera 1");
    video->driver_name = "uvcvideo";
    video->operations = &uvc_operations;
    video->driver_data = camera;
    video->parent = (device_t *)&interface->device;
}

static void *uvc_probe(usb_device_t *device, const usb_interface_t *interface) {
    if (interface->descriptor.interface_subclass != VIDEO_SUBCLASS_CONTROL) return NULL;
    uvc_camera_t *camera = kmalloc(sizeof(uvc_camera_t));
    if (!camera) return NULL;
    memory_zero(camera, sizeof(*camera));
    camera->usb = device;
    usb_descriptor_range_t configuration = usb_device_configuration(device);
    if (uvc_description_parse(&configuration, interface->descriptor.interface_number, &camera->description) != 0
        || !(camera->request_buffer = xhci_dma_allocate(device->controller, 1, &camera->request_physical))
        || uvc_format_initialize(camera) != 0) {
        uvc_release(&camera->video);
        return NULL;
    }
    controls_create(camera);
    names_fill(camera, interface);
    return video_device_register(&camera->video) == 0 ? camera : NULL;
}

/* The slot is gone already; open files keep the video device, and the camera with it, until their last close. */
static void uvc_disconnect(void *driver_data) {
    uvc_camera_t *camera = driver_data;
    video_device_disconnect(&camera->video);
}

const usb_class_driver_t uvc_driver = {
    .interface_class = USB_CLASS_VIDEO,
    .probe = uvc_probe,
    .disconnect = uvc_disconnect,
};
