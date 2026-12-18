/* kernel/drivers/camera/video4linux/video_device.h — V4L2 capture nodes /dev/videoN: ioctl dispatch, controls, buffer queue, unplug (see docs/drivers/camera.md). */
#pragma once
#include <stdint.h>
#include "v4l2_uapi.h"
#include "video_queue.h"
#include "device/device.h"
#include "lib/locks/sleep_lock.h"

#define VIDEO_DEVICE_MAXIMUM 8
#define VIDEO_TEXT_LENGTH    32

/* An integer or boolean control; a device's controls are sorted by id. */
typedef struct {
    uint32_t id;
    uint32_t type;                  /* V4L2_CTRL_TYPE_INTEGER or V4L2_CTRL_TYPE_BOOLEAN */
    const char *name;
    int32_t  minimum;
    int32_t  maximum;
    int32_t  step;
    int32_t  default_value;
    uint8_t  readable;
    uint8_t  writable;
} video_control_t;

struct video_device;

/* Called with the device lock held; stream callbacks must not take it. */
typedef struct {
    int64_t  (*ioctl)(struct video_device *device, uint32_t request, void *argument);   /* formats and frame rates; -ENOTTY when unknown */
    uint32_t (*frame_bytes)(struct video_device *device);   /* sizeimage of the current format, for REQBUFS */
    int      (*stream_start)(struct video_device *device);
    void     (*stream_stop)(struct video_device *device);   /* no buffer is touched once it returns */
    int      (*control_get)(struct video_device *device, uint32_t control_index, int32_t *value);
    int      (*control_set)(struct video_device *device, uint32_t control_index, int32_t value);
    void     (*release)(struct video_device *device);       /* the last reference is gone */
} video_device_operations_t;

typedef struct video_device {
    const video_device_operations_t *operations;
    void    *driver_data;
    device_t *parent;
    const char *driver_name;
    char     card[VIDEO_TEXT_LENGTH];
    char     bus_info[VIDEO_TEXT_LENGTH];
    char     input_name[VIDEO_TEXT_LENGTH];
    const video_control_t *controls;
    uint32_t control_count;
    /* Set by video_device_register. */
    int      index;
    uint8_t  disconnected;          /* atomic; set under lock */
    uint32_t references;            /* atomic: the driver's and the node's */
    sleep_lock_t lock;              /* ioctls, mmap, close and the driver's operations, like Linux uvc_streaming.mutex */
    video_queue_t queue;
    device_t device;                /* /sys/class/video4linux/videoN */
} video_device_t;

/* Creates /dev/videoN and its class device: 0, or -1 after the device was released through operations->release. */
int  video_device_register(video_device_t *device);
/* Unplug: stops the stream, fails waiters with EIO and new calls with ENODEV, removes the node, drops the driver's reference. */
void video_device_disconnect(video_device_t *device);
