/* kernel/drivers/camera/uvc/uvc.h — USB Video Class 1.0-1.5 cameras on V4L2 (Linux uvcvideo); see docs/drivers/camera.md. */
#pragma once
#include <stdint.h>
#include "drivers/camera/video4linux/video_device.h"
#include "drivers/usb/usb.h"
#include "drivers/usb/stream/usb_stream.h"

#define UVC_MAXIMUM_FORMATS          6
#define UVC_MAXIMUM_FRAMES           32
#define UVC_MAXIMUM_INTERVALS        8
#define UVC_MAXIMUM_ALTERNATES       16
#define UVC_MAXIMUM_CONTROLS         11
#define UVC_PROBE_MAXIMUM_LENGTH     48     /* UVC 1.5 video probe and commit control */
#define UVC_INTERVAL_UNITS_PER_SECOND 10000000u   /* frame intervals count 100 ns */

/* Class requests (UVC 1.5 table A-8). */
#define UVC_SET_CURRENT    0x01
#define UVC_GET_CURRENT    0x81
#define UVC_GET_MINIMUM    0x82
#define UVC_GET_MAXIMUM    0x83
#define UVC_GET_RESOLUTION 0x84
#define UVC_GET_INFO       0x86
#define UVC_GET_DEFAULT    0x87
#define UVC_PROBE_CONTROL  0x01
#define UVC_COMMIT_CONTROL 0x02
#define UVC_REQUEST_GET    (USB_REQUEST_DIRECTION_IN | USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_INTERFACE)
#define UVC_REQUEST_SET    (USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_INTERFACE)

typedef struct {
    uint8_t  index;                 /* bFrameIndex */
    uint16_t width;
    uint16_t height;
    uint32_t maximum_frame_bytes;   /* dwMaxVideoFrameBufferSize, computed from the depth for uncompressed frames */
    uint32_t default_interval;
    uint8_t  interval_count;        /* discrete intervals; 0: intervals[0..2] are minimum, maximum and step */
    uint32_t intervals[UVC_MAXIMUM_INTERVALS];
} uvc_frame_t;

typedef struct {
    uint8_t  index;                 /* bFormatIndex */
    uint32_t fourcc;
    uint8_t  bits_per_pixel;        /* 0 for MJPEG */
    uint8_t  default_frame_index;
    uint8_t  frame_count;
    uvc_frame_t frames[UVC_MAXIMUM_FRAMES];
} uvc_format_t;

typedef struct {
    uint8_t  alternate_setting;
    usb_endpoint_t endpoint;
} uvc_alternate_t;

/* What the descriptors say: parsed once at probe, never changed. */
typedef struct {
    uint16_t version;               /* bcdUVC */
    uint8_t  control_interface;
    uint8_t  streaming_interface;
    uint8_t  processing_unit;       /* bUnitID, 0 when none */
    uint32_t processing_controls;   /* its bmControls */
    uint8_t  endpoint_address;      /* video data, from the input header */
    uint8_t  bulk;
    usb_endpoint_t bulk_endpoint;
    uint8_t  alternate_count;
    uvc_alternate_t alternates[UVC_MAXIMUM_ALTERNATES];
    uint8_t  format_count;
    uvc_format_t formats[UVC_MAXIMUM_FORMATS];
} uvc_description_t;

typedef struct {
    uint8_t  bytes[UVC_PROBE_MAXIMUM_LENGTH];
} uvc_probe_t;

/* One payload of a bulk stream spans transfers until a short one or dwMaxPayloadTransferSize (Linux uvc_video_decode_bulk). */
typedef struct {
    uint8_t  *buffer;               /* DMA memory while streaming, abandoned once a cancel failed */
    uint64_t buffer_physical;
    uint32_t transfer_bytes;        /* up to the next 64 KiB boundary, which one TRB never crosses */
    uint32_t payload_bytes;         /* received so far */
    uint32_t payload_maximum;
    uint8_t  header_flags;          /* of the payload's first transfer */
    uint8_t  in_payload;
    uint8_t  skip_payload;          /* its header was malformed */
} uvc_bulk_t;

struct uvc_control_mapping;

/* Locking: the video lock (video.lock) for everything but the streaming block, which transfer callbacks use under the xHCI lock. */
typedef struct {
    video_device_t video;           /* first: the V4L2 core hands it back to the driver */
    usb_device_t *usb;
    uvc_description_t description;
    uint8_t  *request_buffer;       /* one DMA page for class requests */
    uint64_t request_physical;
    const uvc_format_t *format;     /* S_FMT's choice */
    const uvc_frame_t *frame;
    uint32_t interval;
    uvc_probe_t probe;              /* last probe answer: frame size and payload size */
    uint8_t  probe_length;
    /* Streaming, set up under the video lock before the first transfer. */
    uint8_t  running;               /* callbacks resubmit; cleared under the xHCI lock to stop them */
    uint8_t  stuck;                 /* a stop failed: the device may still write the bulk buffer */
    int      last_identifier;       /* FID of the last payload, -1 after STREAMON */
    video_buffer_t *buffer;         /* the frame being filled, NULL while a frame is dropped */
    usb_stream_t *stream;           /* isochronous streaming */
    uvc_bulk_t bulk;
    const struct uvc_control_mapping *control_mappings[UVC_MAXIMUM_CONTROLS];
    video_control_t controls[UVC_MAXIMUM_CONTROLS];
} uvc_camera_t;

/* uvc_descriptors.c: the camera's control and streaming interfaces from the configuration (untrusted); 0 or -1. */
int  uvc_description_parse(const usb_descriptor_range_t *configuration, uint8_t control_interface, uvc_description_t *description);
const uvc_format_t *uvc_format_find(const uvc_description_t *description, uint32_t fourcc);
const uvc_frame_t  *uvc_frame_find(const uvc_format_t *format, uint8_t frame_index);

/* uvc.c: a class request through the camera's DMA page; transferred bytes or -1. */
int  uvc_request(uvc_camera_t *camera, const usb_control_request_t *request);

/* uvc_format.c: format, frame size and frame rate ioctls with probe negotiation. */
int64_t  uvc_format_ioctl(video_device_t *video, uint32_t request, void *argument);
uint32_t uvc_frame_bytes(video_device_t *video);
uint32_t uvc_payload_bytes(const uvc_camera_t *camera);
int      uvc_format_initialize(uvc_camera_t *camera);
int      uvc_commit(uvc_camera_t *camera);

/* uvc_stream.c: isochronous or bulk transfers and payload decoding; their memory exists only while streaming. */
int  uvc_stream_start(video_device_t *video);
void uvc_stream_stop(video_device_t *video);
