/* kernel/drivers/camera/uvc/uvc_format.c — UVC formats, frame sizes and rates with probe negotiation, like Linux uvc_v4l2.c (see docs/drivers/camera.md). */
#include "uvc.h"
#include "lib/memory.h"
#include "lib/text/text.h"

#define PROBE_LENGTH_1_0           26
#define PROBE_LENGTH_1_1           34
#define PROBE_LENGTH_1_5           48
#define UVC_VERSION_1_1            0x0110
#define UVC_VERSION_1_5            0x0150
#define PROBE_HINT                 0
#define PROBE_FORMAT_INDEX         2
#define PROBE_FRAME_INDEX          3
#define PROBE_INTERVAL             4
#define PROBE_MAXIMUM_FRAME_BYTES  18
#define HINT_KEEP_FRAME_INTERVAL   0x0001
#define FRACTION_TERMS             8      /* Linux uvc_simplify_fraction(..., 8, 333) */
#define FRACTION_THRESHOLD         333
#define V4L2_PIX_FMT_PRIV_MAGIC    0xFEEDCAFEu

typedef struct {
    const uvc_format_t *format;
    const uvc_frame_t *frame;
    uint32_t interval;
    uvc_probe_t probe;
} selection_t;

static uint32_t read32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static void write32(uint8_t *bytes, uint32_t value) {
    for (int index = 0; index < 4; index++) bytes[index] = (uint8_t)(value >> (8 * index));
}

static uvc_camera_t *camera_of(video_device_t *video) { return (uvc_camera_t *)video; }

static uint8_t probe_length(uint16_t version) {
    if (version >= UVC_VERSION_1_5) return PROBE_LENGTH_1_5;
    return version >= UVC_VERSION_1_1 ? PROBE_LENGTH_1_1 : PROBE_LENGTH_1_0;
}

/* Probe or commit control of the streaming interface; a GET shorter than UVC 1.0's 26 bytes fails. */
static int probe_transfer(uvc_camera_t *camera, uint8_t request, uint8_t control, uvc_probe_t *probe) {
    usb_control_request_t transfer = {
        .request_type = request == UVC_SET_CURRENT ? UVC_REQUEST_SET : UVC_REQUEST_GET, .request = request,
        .value = (uint16_t)(control << 8), .index = camera->description.streaming_interface, .length = camera->probe_length,
    };
    if (request == UVC_SET_CURRENT) memory_copy(camera->request_buffer, probe->bytes, camera->probe_length);
    else memory_zero(camera->request_buffer, camera->probe_length);
    int transferred = uvc_request(camera, &transfer);
    if (transferred < 0 || (request != UVC_SET_CURRENT && transferred < PROBE_LENGTH_1_0)) return -EIO;
    if (request != UVC_SET_CURRENT) memory_copy(probe->bytes, camera->request_buffer, camera->probe_length);
    return 0;
}

int uvc_commit(uvc_camera_t *camera) {
    return probe_transfer(camera, UVC_SET_CURRENT, UVC_COMMIT_CONTROL, &camera->probe);
}

/* Linux uvc_fixup_video_ctrl: uncompressed frames are always their full size, whatever the device says. */
static void selection_from_answer(const uvc_camera_t *camera, selection_t *selection) {
    const uvc_format_t *format = NULL;
    for (uint8_t index = 0; index < camera->description.format_count; index++)
        if (camera->description.formats[index].index == selection->probe.bytes[PROBE_FORMAT_INDEX]) format = &camera->description.formats[index];
    const uvc_frame_t *frame = format ? uvc_frame_find(format, selection->probe.bytes[PROBE_FRAME_INDEX]) : NULL;
    if (frame) {
        selection->format = format;
        selection->frame = frame;
    }
    uint32_t interval = read32(selection->probe.bytes + PROBE_INTERVAL);
    if (interval) selection->interval = interval;
    if (selection->format->bits_per_pixel || !read32(selection->probe.bytes + PROBE_MAXIMUM_FRAME_BYTES))
        write32(selection->probe.bytes + PROBE_MAXIMUM_FRAME_BYTES, selection->frame->maximum_frame_bytes);
}

/* Linux uvc_probe_video: the device adjusts the request and answers with the frame and payload sizes. */
static int selection_probe(uvc_camera_t *camera, selection_t *selection) {
    memory_zero(&selection->probe, sizeof(selection->probe));
    selection->probe.bytes[PROBE_HINT] = HINT_KEEP_FRAME_INTERVAL;
    selection->probe.bytes[PROBE_FORMAT_INDEX] = selection->format->index;
    selection->probe.bytes[PROBE_FRAME_INDEX] = selection->frame->index;
    write32(selection->probe.bytes + PROBE_INTERVAL, selection->interval);
    if (probe_transfer(camera, UVC_SET_CURRENT, UVC_PROBE_CONTROL, &selection->probe) != 0
        || probe_transfer(camera, UVC_GET_CURRENT, UVC_PROBE_CONTROL, &selection->probe) != 0) return -EIO;
    selection_from_answer(camera, selection);
    return 0;
}

static void selection_store(uvc_camera_t *camera, const selection_t *selection) {
    camera->format = selection->format;
    camera->frame = selection->frame;
    camera->interval = selection->interval;
    camera->probe = selection->probe;
}

/* ── Fractions (Linux uvc_simplify_fraction and uvc_fraction_to_interval) ── */

static struct v4l2_fract interval_fraction(uint32_t interval) {
    uint32_t terms[FRACTION_TERMS];
    uint32_t numerator = interval, denominator = UVC_INTERVAL_UNITS_PER_SECOND, count = 0;
    while (count < FRACTION_TERMS && denominator) {
        terms[count] = numerator / denominator;
        if (terms[count] >= FRACTION_THRESHOLD) {
            if (count < 2) count++;
            break;
        }
        uint32_t remainder = numerator - terms[count] * denominator;
        numerator = denominator;
        denominator = remainder;
        count++;
    }
    uint32_t low = 0, high = 1;
    for (uint32_t index = count; index > 0; index--) {
        uint32_t previous = high;
        high = terms[index - 1] * high + low;
        low = previous;
    }
    return (struct v4l2_fract){ high, low };
}

static uint32_t fraction_interval(struct v4l2_fract fraction) {
    if (!fraction.denominator) return UINT32_MAX;
    uint64_t interval = (uint64_t)fraction.numerator * UVC_INTERVAL_UNITS_PER_SECOND / fraction.denominator;
    return interval > UINT32_MAX ? UINT32_MAX : (uint32_t)interval;
}

/* Linux uvc_try_frame_interval: the nearest discrete interval, or the range rounded to its step. */
static uint32_t interval_nearest(const uvc_frame_t *frame, uint32_t interval) {
    if (frame->interval_count == 0) {
        uint32_t minimum = frame->intervals[0], maximum = frame->intervals[1], step = frame->intervals[2];
        if (interval <= minimum) return minimum;
        uint64_t rounded = minimum + ((uint64_t)interval - minimum + step / 2) / step * step;
        return rounded > maximum ? maximum : (uint32_t)rounded;
    }
    uint32_t best = frame->intervals[0];
    for (uint8_t index = 1; index < frame->interval_count; index++) {
        uint32_t candidate = frame->intervals[index];
        uint32_t distance = candidate > interval ? candidate - interval : interval - candidate;
        uint32_t best_distance = best > interval ? best - interval : interval - best;
        if (distance < best_distance) best = candidate;
    }
    return best;
}

/* ── ioctls ────────────────────────────────────────────────────────────── */

static const char *format_description(uint32_t fourcc) {
    switch (fourcc) {
    case V4L2_PIX_FMT_YUYV: return "YUYV 4:2:2";
    case V4L2_PIX_FMT_UYVY: return "UYVY 4:2:2";
    case V4L2_PIX_FMT_NV12: return "Y/UV 4:2:0";
    default:                return "Motion-JPEG";
    }
}

static int64_t format_enumerate(const uvc_camera_t *camera, struct v4l2_fmtdesc *description) {
    if (description->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || description->index >= camera->description.format_count) return -EINVAL;
    const uvc_format_t *format = &camera->description.formats[description->index];
    uint32_t index = description->index;
    memory_zero(description, sizeof(*description));
    description->index = index;
    description->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    description->flags = format->bits_per_pixel ? 0 : V4L2_FMT_FLAG_COMPRESSED;
    text_t text = { (char *)description->description, 0, sizeof(description->description), 0 };
    text_append(&text, format_description(format->fourcc));
    description->pixelformat = format->fourcc;
    return 0;
}

static void format_fill(const selection_t *selection, struct v4l2_format *format) {
    struct v4l2_pix_format *pixels = &format->fmt.pix;
    const uvc_frame_t *frame = selection->frame;
    memory_zero(&format->fmt, sizeof(format->fmt));
    format->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    pixels->width = frame->width;
    pixels->height = frame->height;
    pixels->pixelformat = selection->format->fourcc;
    pixels->field = V4L2_FIELD_NONE;
    if (selection->format->fourcc == V4L2_PIX_FMT_NV12) pixels->bytesperline = frame->width;
    else pixels->bytesperline = (uint32_t)frame->width * selection->format->bits_per_pixel / 8;
    pixels->sizeimage = read32(selection->probe.bytes + PROBE_MAXIMUM_FRAME_BYTES);
    pixels->colorspace = V4L2_COLORSPACE_SRGB;
    pixels->priv = V4L2_PIX_FMT_PRIV_MAGIC;
}

static selection_t current_selection(const uvc_camera_t *camera) {
    return (selection_t){ camera->format, camera->frame, camera->interval, camera->probe };
}

/* Linux uvc_v4l2_try_format: an unknown format becomes the default one, the size the nearest by area difference. */
static const uvc_frame_t *frame_nearest(const uvc_format_t *format, uint32_t width, uint32_t height) {
    const uvc_frame_t *best = &format->frames[0];
    uint64_t best_distance = UINT64_MAX;
    for (uint8_t index = 0; index < format->frame_count && best_distance; index++) {
        const uvc_frame_t *frame = &format->frames[index];
        uint64_t overlap = (uint64_t)(frame->width < width ? frame->width : width) * (frame->height < height ? frame->height : height);
        uint64_t distance = (uint64_t)frame->width * frame->height + (uint64_t)width * height - 2 * overlap;
        if (distance < best_distance) {
            best_distance = distance;
            best = frame;
        }
    }
    return best;
}

static int64_t format_try(uvc_camera_t *camera, struct v4l2_format *format, int apply) {
    if (format->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) return -EINVAL;
    if (apply && camera->video.queue.count) return -EBUSY;
    selection_t selection;
    selection.format = uvc_format_find(&camera->description, format->fmt.pix.pixelformat);
    if (!selection.format) selection.format = &camera->description.formats[0];
    selection.frame = frame_nearest(selection.format, format->fmt.pix.width, format->fmt.pix.height);
    selection.interval = selection.frame->default_interval;
    if (selection_probe(camera, &selection) != 0) return -EIO;
    if (apply) selection_store(camera, &selection);
    format_fill(&selection, format);
    return 0;
}

static int64_t frame_sizes(const uvc_camera_t *camera, struct v4l2_frmsizeenum *sizes) {
    const uvc_format_t *format = uvc_format_find(&camera->description, sizes->pixel_format);
    if (!format || sizes->index >= format->frame_count) return -EINVAL;
    const uvc_frame_t *frame = &format->frames[sizes->index];
    sizes->type = V4L2_FRMSIZE_TYPE_DISCRETE;
    sizes->discrete.width = frame->width;
    sizes->discrete.height = frame->height;
    memory_zero(sizes->reserved, sizeof(sizes->reserved));
    return 0;
}

static const uvc_frame_t *frame_by_size(const uvc_format_t *format, uint32_t width, uint32_t height) {
    for (uint8_t index = 0; index < format->frame_count; index++)
        if (format->frames[index].width == width && format->frames[index].height == height) return &format->frames[index];
    return NULL;
}

static int64_t frame_intervals(const uvc_camera_t *camera, struct v4l2_frmivalenum *intervals) {
    const uvc_format_t *format = uvc_format_find(&camera->description, intervals->pixel_format);
    const uvc_frame_t *frame = format ? frame_by_size(format, intervals->width, intervals->height) : NULL;
    if (!frame) return -EINVAL;
    memory_zero(intervals->reserved, sizeof(intervals->reserved));
    if (frame->interval_count) {
        if (intervals->index >= frame->interval_count) return -EINVAL;
        intervals->type = V4L2_FRMIVAL_TYPE_DISCRETE;
        intervals->discrete = interval_fraction(frame->intervals[intervals->index]);
        return 0;
    }
    if (intervals->index) return -EINVAL;
    intervals->type = V4L2_FRMIVAL_TYPE_STEPWISE;
    intervals->stepwise.min = interval_fraction(frame->intervals[0]);
    intervals->stepwise.max = interval_fraction(frame->intervals[1]);
    intervals->stepwise.step = interval_fraction(frame->intervals[2]);
    return 0;
}

static void parameters_fill(uint32_t interval, struct v4l2_streamparm *parameters) {
    memory_zero(&parameters->parm, sizeof(parameters->parm));
    parameters->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    parameters->parm.capture.timeperframe = interval_fraction(interval);
}

static int64_t parameters_set(uvc_camera_t *camera, struct v4l2_streamparm *parameters) {
    if (parameters->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) return -EINVAL;
    if (camera->video.queue.streaming) return -EBUSY;
    selection_t selection = current_selection(camera);
    selection.interval = interval_nearest(camera->frame, fraction_interval(parameters->parm.capture.timeperframe));
    if (selection_probe(camera, &selection) != 0) return -EIO;
    selection_store(camera, &selection);
    parameters_fill(camera->interval, parameters);
    return 0;
}

int64_t uvc_format_ioctl(video_device_t *video, uint32_t request, void *argument) {
    uvc_camera_t *camera = camera_of(video);
    switch (request) {
    case VIDIOC_ENUM_FMT: return format_enumerate(camera, argument);
    case VIDIOC_G_FMT: {
        struct v4l2_format *format = argument;
        if (format->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) return -EINVAL;
        selection_t selection = current_selection(camera);
        format_fill(&selection, format);
        return 0;
    }
    case VIDIOC_TRY_FMT: return format_try(camera, argument, 0);
    case VIDIOC_S_FMT: return format_try(camera, argument, 1);
    case VIDIOC_ENUM_FRAMESIZES: return frame_sizes(camera, argument);
    case VIDIOC_ENUM_FRAMEINTERVALS: return frame_intervals(camera, argument);
    case VIDIOC_G_PARM: {
        struct v4l2_streamparm *parameters = argument;
        if (parameters->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) return -EINVAL;
        parameters_fill(camera->interval, parameters);
        return 0;
    }
    case VIDIOC_S_PARM: return parameters_set(camera, argument);
    default: return -ENOTTY;
    }
}

uint32_t uvc_frame_bytes(video_device_t *video) {
    return read32(camera_of(video)->probe.bytes + PROBE_MAXIMUM_FRAME_BYTES);
}

uint32_t uvc_payload_bytes(const uvc_camera_t *camera) {
    return read32(camera->probe.bytes + PROBE_MAXIMUM_FRAME_BYTES + 4);
}

/* Linux uvc_video_init: alternate setting 0, then the device's default probe picks the first format. */
int uvc_format_initialize(uvc_camera_t *camera) {
    camera->probe_length = probe_length(camera->description.version);
    if (usb_interface_select_alternate(camera->usb, camera->description.streaming_interface, 0) != 0) return -1;
    selection_t selection = { &camera->description.formats[0], NULL, 0, { { 0 } } };
    if (probe_transfer(camera, UVC_GET_DEFAULT, UVC_PROBE_CONTROL, &selection.probe) != 0
        && probe_transfer(camera, UVC_GET_CURRENT, UVC_PROBE_CONTROL, &selection.probe) != 0) memory_zero(&selection.probe, sizeof(selection.probe));
    const uvc_frame_t *default_frame = uvc_frame_find(selection.format, selection.format->default_frame_index);
    selection.frame = default_frame ? default_frame : &selection.format->frames[0];
    selection.interval = selection.frame->default_interval;
    selection_from_answer(camera, &selection);
    selection.interval = interval_nearest(selection.frame, selection.interval);
    selection_store(camera, &selection);
    return 0;
}
