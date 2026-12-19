/* kernel/drivers/camera/video4linux/v4l2_uapi.h — Linux V4L2 ioctl ABI (include/uapi/linux/videodev2.h, x86_64) for /dev/video* (see docs/drivers/camera.md). */
#pragma once
#include <stdint.h>
#include "compatibility/linux/linux_uapi.h"

#define V4L2_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define V4L2_PIX_FMT_YUYV  V4L2_FOURCC('Y', 'U', 'Y', 'V')
#define V4L2_PIX_FMT_UYVY  V4L2_FOURCC('U', 'Y', 'V', 'Y')
#define V4L2_PIX_FMT_NV12  V4L2_FOURCC('N', 'V', '1', '2')
#define V4L2_PIX_FMT_MJPEG V4L2_FOURCC('M', 'J', 'P', 'G')

#define V4L2_BUF_TYPE_VIDEO_CAPTURE 1
#define V4L2_MEMORY_MMAP            1
#define V4L2_FIELD_NONE             1
#define V4L2_COLORSPACE_SRGB        8

#define V4L2_CAP_VIDEO_CAPTURE   0x00000001u
#define V4L2_CAP_EXT_PIX_FORMAT  0x00200000u
#define V4L2_CAP_STREAMING       0x04000000u
#define V4L2_CAP_DEVICE_CAPS     0x80000000u
#define V4L2_CAP_TIMEPERFRAME    0x1000u

#define V4L2_FMT_FLAG_COMPRESSED 0x0001u
#define V4L2_FRMSIZE_TYPE_DISCRETE  1
#define V4L2_FRMIVAL_TYPE_DISCRETE  1
#define V4L2_FRMIVAL_TYPE_STEPWISE  3
#define V4L2_INPUT_TYPE_CAMERA      2

#define V4L2_BUF_CAP_SUPPORTS_MMAP           (1u << 0)
#define V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS  (1u << 4)
#define V4L2_BUF_FLAG_MAPPED              0x00000001u
#define V4L2_BUF_FLAG_QUEUED              0x00000002u
#define V4L2_BUF_FLAG_DONE                0x00000004u
#define V4L2_BUF_FLAG_ERROR               0x00000040u
#define V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC 0x00002000u
#define V4L2_BUF_FLAG_TSTAMP_SRC_SOE      0x00010000u

#define V4L2_CTRL_TYPE_INTEGER       1
#define V4L2_CTRL_TYPE_BOOLEAN       2
#define V4L2_CTRL_ID_MASK            0x0FFFFFFFu
#define V4L2_CTRL_CLASS_MASK         0x0FFF0000u
#define V4L2_CTRL_WHICH_CUR_VAL      0
#define V4L2_CTRL_WHICH_DEF_VAL      0x0F000000u
#define V4L2_CTRL_FLAG_READ_ONLY     0x0004u
#define V4L2_CTRL_FLAG_WRITE_ONLY    0x0040u
#define V4L2_CTRL_FLAG_NEXT_CTRL     0x80000000u
#define V4L2_CTRL_FLAG_NEXT_COMPOUND 0x40000000u
#define V4L2_CID_BASE                0x00980900u
#define V4L2_CID_BRIGHTNESS          (V4L2_CID_BASE + 0)
#define V4L2_CID_CONTRAST            (V4L2_CID_BASE + 1)
#define V4L2_CID_SATURATION          (V4L2_CID_BASE + 2)
#define V4L2_CID_HUE                 (V4L2_CID_BASE + 3)
#define V4L2_CID_AUTO_WHITE_BALANCE  (V4L2_CID_BASE + 12)
#define V4L2_CID_GAMMA               (V4L2_CID_BASE + 16)
#define V4L2_CID_GAIN                (V4L2_CID_BASE + 19)
#define V4L2_CID_HUE_AUTO            (V4L2_CID_BASE + 25)
#define V4L2_CID_WHITE_BALANCE_TEMPERATURE (V4L2_CID_BASE + 26)
#define V4L2_CID_SHARPNESS           (V4L2_CID_BASE + 27)
#define V4L2_CID_BACKLIGHT_COMPENSATION (V4L2_CID_BASE + 28)

struct v4l2_capability {
    uint8_t  driver[16];
    uint8_t  card[32];
    uint8_t  bus_info[32];
    uint32_t version;
    uint32_t capabilities;
    uint32_t device_caps;
    uint32_t reserved[3];
};

struct v4l2_fmtdesc {
    uint32_t index;
    uint32_t type;
    uint32_t flags;
    uint8_t  description[32];
    uint32_t pixelformat;
    uint32_t mbus_code;
    uint32_t reserved[3];
};

struct v4l2_pix_format {
    uint32_t width;
    uint32_t height;
    uint32_t pixelformat;
    uint32_t field;
    uint32_t bytesperline;
    uint32_t sizeimage;
    uint32_t colorspace;
    uint32_t priv;
    uint32_t flags;
    uint32_t ycbcr_enc;
    uint32_t quantization;
    uint32_t xfer_func;
};

struct v4l2_format {
    uint32_t type;
    union {
        struct v4l2_pix_format pix;
        uint8_t  raw_data[200];
        uint64_t alignment;      /* the Linux union holds pointers (struct v4l2_window) */
    } fmt;
};

struct v4l2_requestbuffers {
    uint32_t count;
    uint32_t type;
    uint32_t memory;
    uint32_t capabilities;
    uint8_t  flags;
    uint8_t  reserved[3];
};

struct v4l2_timecode {
    uint32_t type;
    uint32_t flags;
    uint8_t  frames;
    uint8_t  seconds;
    uint8_t  minutes;
    uint8_t  hours;
    uint8_t  userbits[4];
};

struct v4l2_buffer {
    uint32_t index;
    uint32_t type;
    uint32_t bytesused;
    uint32_t flags;
    uint32_t field;
    struct timeval timestamp;
    struct v4l2_timecode timecode;
    uint32_t sequence;
    uint32_t memory;
    union {
        uint32_t offset;
        uint64_t userptr;
        int32_t  fd;
    } m;
    uint32_t length;
    uint32_t reserved2;
    uint32_t request_fd;
};

struct v4l2_exportbuffer {
    uint32_t type;
    uint32_t index;
    uint32_t plane;
    uint32_t flags;
    int32_t  fd;
    uint32_t reserved[11];
};

struct v4l2_fract {
    uint32_t numerator;
    uint32_t denominator;
};

struct v4l2_frmsizeenum {
    uint32_t index;
    uint32_t pixel_format;
    uint32_t type;
    union {
        struct { uint32_t width, height; } discrete;
        uint32_t stepwise[6];
    };
    uint32_t reserved[2];
};

struct v4l2_frmivalenum {
    uint32_t index;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t type;
    union {
        struct v4l2_fract discrete;
        struct { struct v4l2_fract min, max, step; } stepwise;
    };
    uint32_t reserved[2];
};

struct v4l2_captureparm {
    uint32_t capability;
    uint32_t capturemode;
    struct v4l2_fract timeperframe;
    uint32_t extendedmode;
    uint32_t readbuffers;
    uint32_t reserved[4];
};

struct v4l2_streamparm {
    uint32_t type;
    union {
        struct v4l2_captureparm capture;
        uint8_t raw_data[200];
    } parm;
};

struct v4l2_input {
    uint32_t index;
    uint8_t  name[32];
    uint32_t type;
    uint32_t audioset;
    uint32_t tuner;
    uint64_t std;
    uint32_t status;
    uint32_t capabilities;
    uint32_t reserved[3];
};

struct v4l2_control {
    uint32_t id;
    int32_t  value;
};

struct v4l2_queryctrl {
    uint32_t id;
    uint32_t type;
    uint8_t  name[32];
    int32_t  minimum;
    int32_t  maximum;
    int32_t  step;
    int32_t  default_value;
    uint32_t flags;
    uint32_t reserved[2];
};

struct v4l2_query_ext_ctrl {
    uint32_t id;
    uint32_t type;
    char     name[32];
    int64_t  minimum;
    int64_t  maximum;
    uint64_t step;
    int64_t  default_value;
    uint32_t flags;
    uint32_t elem_size;
    uint32_t elems;
    uint32_t nr_of_dims;
    uint32_t dims[4];
    uint32_t reserved[32];
};

struct __attribute__((packed)) v4l2_ext_control {
    uint32_t id;
    uint32_t size;
    uint32_t reserved2[1];
    union {
        int32_t  value;
        int64_t  value64;
        uint64_t pointer;
    };
};

struct v4l2_ext_controls {
    uint32_t which;
    uint32_t count;
    uint32_t error_idx;
    int32_t  request_fd;
    uint32_t reserved[1];
    uint64_t controls;      /* user pointer to count struct v4l2_ext_control */
};

_Static_assert(sizeof(struct v4l2_capability) == 104, "v4l2_capability");
_Static_assert(sizeof(struct v4l2_fmtdesc) == 64, "v4l2_fmtdesc");
_Static_assert(sizeof(struct v4l2_format) == 208, "v4l2_format");
_Static_assert(sizeof(struct v4l2_requestbuffers) == 20, "v4l2_requestbuffers");
_Static_assert(sizeof(struct v4l2_buffer) == 88, "v4l2_buffer");
_Static_assert(sizeof(struct v4l2_exportbuffer) == 64, "v4l2_exportbuffer");
_Static_assert(sizeof(struct v4l2_frmsizeenum) == 44, "v4l2_frmsizeenum");
_Static_assert(sizeof(struct v4l2_frmivalenum) == 52, "v4l2_frmivalenum");
_Static_assert(sizeof(struct v4l2_streamparm) == 204, "v4l2_streamparm");
_Static_assert(sizeof(struct v4l2_input) == 80, "v4l2_input");
_Static_assert(sizeof(struct v4l2_queryctrl) == 68, "v4l2_queryctrl");
_Static_assert(sizeof(struct v4l2_query_ext_ctrl) == 232, "v4l2_query_ext_ctrl");
_Static_assert(sizeof(struct v4l2_ext_control) == 20, "v4l2_ext_control");
_Static_assert(sizeof(struct v4l2_ext_controls) == 32, "v4l2_ext_controls");

#define VIDIOC_QUERYCAP            LINUX_IOR('V', 0, sizeof(struct v4l2_capability))
#define VIDIOC_ENUM_FMT            LINUX_IOWR('V', 2, sizeof(struct v4l2_fmtdesc))
#define VIDIOC_G_FMT               LINUX_IOWR('V', 4, sizeof(struct v4l2_format))
#define VIDIOC_S_FMT               LINUX_IOWR('V', 5, sizeof(struct v4l2_format))
#define VIDIOC_REQBUFS             LINUX_IOWR('V', 8, sizeof(struct v4l2_requestbuffers))
#define VIDIOC_QUERYBUF            LINUX_IOWR('V', 9, sizeof(struct v4l2_buffer))
#define VIDIOC_QBUF                LINUX_IOWR('V', 15, sizeof(struct v4l2_buffer))
#define VIDIOC_EXPBUF              LINUX_IOWR('V', 16, sizeof(struct v4l2_exportbuffer))
#define VIDIOC_DQBUF               LINUX_IOWR('V', 17, sizeof(struct v4l2_buffer))
#define VIDIOC_STREAMON            LINUX_IOW('V', 18, sizeof(int32_t))
#define VIDIOC_STREAMOFF           LINUX_IOW('V', 19, sizeof(int32_t))
#define VIDIOC_G_PARM              LINUX_IOWR('V', 21, sizeof(struct v4l2_streamparm))
#define VIDIOC_S_PARM              LINUX_IOWR('V', 22, sizeof(struct v4l2_streamparm))
#define VIDIOC_ENUMINPUT           LINUX_IOWR('V', 26, sizeof(struct v4l2_input))
#define VIDIOC_G_CTRL              LINUX_IOWR('V', 27, sizeof(struct v4l2_control))
#define VIDIOC_S_CTRL              LINUX_IOWR('V', 28, sizeof(struct v4l2_control))
#define VIDIOC_QUERYCTRL           LINUX_IOWR('V', 36, sizeof(struct v4l2_queryctrl))
#define VIDIOC_G_INPUT             LINUX_IOR('V', 38, sizeof(int32_t))
#define VIDIOC_S_INPUT             LINUX_IOWR('V', 39, sizeof(int32_t))
#define VIDIOC_TRY_FMT             LINUX_IOWR('V', 64, sizeof(struct v4l2_format))
#define VIDIOC_G_EXT_CTRLS         LINUX_IOWR('V', 71, sizeof(struct v4l2_ext_controls))
#define VIDIOC_S_EXT_CTRLS         LINUX_IOWR('V', 72, sizeof(struct v4l2_ext_controls))
#define VIDIOC_TRY_EXT_CTRLS       LINUX_IOWR('V', 73, sizeof(struct v4l2_ext_controls))
#define VIDIOC_ENUM_FRAMESIZES     LINUX_IOWR('V', 74, sizeof(struct v4l2_frmsizeenum))
#define VIDIOC_ENUM_FRAMEINTERVALS LINUX_IOWR('V', 75, sizeof(struct v4l2_frmivalenum))
#define VIDIOC_QUERY_EXT_CTRL      LINUX_IOWR('V', 103, sizeof(struct v4l2_query_ext_ctrl))
