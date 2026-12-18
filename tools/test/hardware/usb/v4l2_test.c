/* V4L2 webcam test (smoke step 31; on Linux too, `v4l2_test /dev/videoN` for a real camera): see docs/drivers/camera.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define VIDEO_MAXIMUM       8
#define WAIT_SECONDS        120
#define PATH_LENGTH         32
#define BUFFER_COUNT        4
#define FRAME_TIMEOUT_MS    3000
#define GOOD_FRAMES         8
#define FRAME_ATTEMPTS      64
#define UNPLUG_SECONDS      60
#define NODE_GONE_SECONDS   10
#define CAMERA_COUNT        3
#define JPEG_MARKER_BYTES   2
#define RACE_THREADS        3
#define RACE_PAUSE_MICROSECONDS 500

typedef struct {
    const char *card;               /* product string of the usb_redirect_device.py personality */
    const char *check;              /* check name prefix */
    char path[PATH_LENGTH];
} camera_t;

typedef struct {
    uint32_t fourcc;
    uint32_t width;
    uint32_t height;
} frame_format_t;

typedef struct {
    void *memory[BUFFER_COUNT];
    uint32_t length[BUFFER_COUNT];
    uint32_t count;
} mapping_t;

static int failures;

static void report(const char *camera, const char *name, int passed, const char *detail) {
    if (passed) printf("OCARINA-V4L2-%s-%s-OK\n", camera, name);
    else {
        printf("OCARINA-V4L2-%s-%s-FAIL: %s (errno %d)\n", camera, name, detail, errno);
        failures++;
    }
    fflush(stdout);
}

static int request(int descriptor, unsigned long code, void *argument) {
    int result;
    do result = ioctl(descriptor, code, argument);
    while (result < 0 && errno == EINTR);
    return result;
}

/* ── Formats and controls ─────────────────────────────────────────────── */

static int capability_check(int descriptor, const camera_t *camera) {
    struct v4l2_capability capability;
    uint32_t device_capabilities = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT;
    return request(descriptor, VIDIOC_QUERYCAP, &capability) == 0 && strcmp((char *)capability.driver, "uvcvideo") == 0
        && strcmp((char *)capability.card, camera->card) == 0 && strncmp((char *)capability.bus_info, "usb-", 4) == 0
        && (capability.capabilities & V4L2_CAP_DEVICE_CAPS) && capability.device_caps == device_capabilities;
}

static int frame_size_count(int descriptor, uint32_t fourcc) {
    struct v4l2_frmsizeenum size = { .pixel_format = fourcc };
    while (request(descriptor, VIDIOC_ENUM_FRAMESIZES, &size) == 0 && size.type == V4L2_FRMSIZE_TYPE_DISCRETE) size.index++;
    return (int)size.index;
}

/* YUYV then MJPEG, 160x120 and 320x240 (one size on the invalid camera), 30 and 15 frames per second. */
static int formats_check(int descriptor, int expected_sizes) {
    struct v4l2_fmtdesc yuyv = { .index = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE }, mjpeg = yuyv, past = yuyv;
    mjpeg.index = 1;
    past.index = 2;
    if (request(descriptor, VIDIOC_ENUM_FMT, &yuyv) != 0 || yuyv.pixelformat != V4L2_PIX_FMT_YUYV || yuyv.flags) return 0;
    if (request(descriptor, VIDIOC_ENUM_FMT, &mjpeg) != 0 || mjpeg.pixelformat != V4L2_PIX_FMT_MJPEG
        || !(mjpeg.flags & V4L2_FMT_FLAG_COMPRESSED) || request(descriptor, VIDIOC_ENUM_FMT, &past) == 0) return 0;
    if (frame_size_count(descriptor, V4L2_PIX_FMT_YUYV) != expected_sizes) return 0;
    struct v4l2_frmivalenum fast = { .index = 0, .pixel_format = V4L2_PIX_FMT_YUYV, .width = 160, .height = 120 }, slow = fast;
    slow.index = 1;
    return request(descriptor, VIDIOC_ENUM_FRAMEINTERVALS, &fast) == 0 && fast.type == V4L2_FRMIVAL_TYPE_DISCRETE
        && fast.discrete.numerator == 1 && fast.discrete.denominator == 30
        && request(descriptor, VIDIOC_ENUM_FRAMEINTERVALS, &slow) == 0 && slow.discrete.denominator == 15;
}

static int format_set(int descriptor, const frame_format_t *wanted, unsigned long code, struct v4l2_format *format) {
    memset(format, 0, sizeof(*format));
    format->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    format->fmt.pix.pixelformat = wanted->fourcc;
    format->fmt.pix.width = wanted->width;
    format->fmt.pix.height = wanted->height;
    return request(descriptor, code, format);
}

static int rate_set(int descriptor, uint32_t frames_per_second) {
    struct v4l2_streamparm parameters = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    parameters.parm.capture.timeperframe = (struct v4l2_fract){ 1, frames_per_second };
    struct v4l2_streamparm current = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    return request(descriptor, VIDIOC_S_PARM, &parameters) == 0 && parameters.parm.capture.timeperframe.denominator == frames_per_second
        && request(descriptor, VIDIOC_G_PARM, &current) == 0 && current.parm.capture.timeperframe.denominator == frames_per_second;
}

/* TRY_FMT picks the nearest size without changing the format; S_FMT and S_PARM change it. */
static int format_check(int descriptor) {
    struct v4l2_format tried, before, set;
    frame_format_t near_large = { V4L2_PIX_FMT_YUYV, 300, 200 }, small = { V4L2_PIX_FMT_YUYV, 160, 120 };
    before.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (request(descriptor, VIDIOC_G_FMT, &before) != 0) return 0;
    if (format_set(descriptor, &near_large, VIDIOC_TRY_FMT, &tried) != 0 || tried.fmt.pix.width != 320 || tried.fmt.pix.height != 240
        || tried.fmt.pix.bytesperline != 640 || tried.fmt.pix.sizeimage != 320 * 240 * 2 || tried.fmt.pix.field != V4L2_FIELD_NONE) return 0;
    struct v4l2_format after = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    if (request(descriptor, VIDIOC_G_FMT, &after) != 0 || after.fmt.pix.width != before.fmt.pix.width) return 0;
    if (format_set(descriptor, &small, VIDIOC_S_FMT, &set) != 0 || set.fmt.pix.sizeimage != 160 * 120 * 2) return 0;
    return rate_set(descriptor, 15) && rate_set(descriptor, 30);
}

static int control_value(int descriptor, uint32_t id, int32_t *value) {
    struct v4l2_control control = { .id = id };
    int result = request(descriptor, VIDIOC_G_CTRL, &control);
    *value = control.value;
    return result;
}

/* The fake camera's processing unit: brightness -64..64, contrast, saturation and gain, in id order. */
static int controls_check(int descriptor) {
    static const uint32_t expected[] = { V4L2_CID_BRIGHTNESS, V4L2_CID_CONTRAST, V4L2_CID_SATURATION, V4L2_CID_GAIN };
    struct v4l2_queryctrl query = { .id = V4L2_CTRL_FLAG_NEXT_CTRL };
    unsigned found = 0;
    while (request(descriptor, VIDIOC_QUERYCTRL, &query) == 0) {
        if (found >= sizeof(expected) / sizeof(expected[0]) || query.id != expected[found]) return 0;
        if (query.id == V4L2_CID_BRIGHTNESS && (query.minimum != -64 || query.maximum != 64 || query.default_value != 0)) return 0;
        found++;
        query.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }
    if (found != sizeof(expected) / sizeof(expected[0])) return 0;
    struct v4l2_control brightness = { V4L2_CID_BRIGHTNESS, 100 };
    int32_t value;
    if (request(descriptor, VIDIOC_S_CTRL, &brightness) != 0 || control_value(descriptor, V4L2_CID_BRIGHTNESS, &value) != 0 || value != 64) return 0;
    brightness.value = 10;
    if (request(descriptor, VIDIOC_S_CTRL, &brightness) != 0 || control_value(descriptor, V4L2_CID_BRIGHTNESS, &value) != 0 || value != 10) return 0;
    struct v4l2_ext_control values[2] = { { .id = V4L2_CID_CONTRAST, .value = 40 }, { .id = V4L2_CID_SATURATION, .value = 70 } };
    struct v4l2_ext_controls list = { .which = V4L2_CTRL_WHICH_CUR_VAL, .count = 2, .controls = values };
    if (request(descriptor, VIDIOC_S_EXT_CTRLS, &list) != 0) return 0;
    values[0].value = values[1].value = 0;
    struct v4l2_query_ext_ctrl gain = { .id = V4L2_CID_GAIN };
    return request(descriptor, VIDIOC_G_EXT_CTRLS, &list) == 0 && values[0].value == 40 && values[1].value == 70
        && request(descriptor, VIDIOC_QUERY_EXT_CTRL, &gain) == 0 && gain.maximum == 255;
}

/* ── Buffers ──────────────────────────────────────────────────────────── */

static int buffers_map(int descriptor, mapping_t *mapping, uint32_t count) {
    struct v4l2_requestbuffers buffers = { .count = count, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    memset(mapping, 0, sizeof(*mapping));
    if (request(descriptor, VIDIOC_REQBUFS, &buffers) != 0 || buffers.count == 0 || buffers.count > BUFFER_COUNT) return -1;
    for (uint32_t index = 0; index < buffers.count; index++) {
        struct v4l2_buffer buffer = { .index = index, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (request(descriptor, VIDIOC_QUERYBUF, &buffer) != 0) return -1;
        mapping->memory[index] = mmap(NULL, buffer.length, PROT_READ, MAP_SHARED, descriptor, buffer.m.offset);
        if (mapping->memory[index] == MAP_FAILED) return -1;
        mapping->length[index] = buffer.length;
        mapping->count++;
        if (request(descriptor, VIDIOC_QBUF, &buffer) != 0) return -1;
    }
    return 0;
}

static void buffers_unmap(int descriptor, mapping_t *mapping) {
    for (uint32_t index = 0; index < mapping->count; index++) munmap(mapping->memory[index], mapping->length[index]);
    struct v4l2_requestbuffers none = { .count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    request(descriptor, VIDIOC_REQBUFS, &none);
    mapping->count = 0;
}

static int stream_switch(int descriptor, unsigned long code) {
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    return request(descriptor, code, &type);
}

/* Waits for a frame with epoll, then dequeues it: 0, or -1 with errno. */
static int frame_wait(int descriptor, int poller, struct v4l2_buffer *buffer) {
    struct epoll_event event;
    int ready = epoll_wait(poller, &event, 1, FRAME_TIMEOUT_MS);
    if (ready <= 0) {
        if (ready == 0) errno = ETIMEDOUT;
        return -1;
    }
    memset(buffer, 0, sizeof(*buffer));
    buffer->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer->memory = V4L2_MEMORY_MMAP;
    return request(descriptor, VIDIOC_DQBUF, buffer);
}

/* YUYV frame n of the fake camera: byte x of row y is (x + y + n) mod 256. */
static int yuyv_valid(const uint8_t *frame, const frame_format_t *format, uint32_t bytes_used) {
    uint32_t row_bytes = format->width * 2;
    if (bytes_used != row_bytes * format->height) return 0;
    for (uint32_t y = 0; y < format->height; y++)
        for (uint32_t x = 0; x < row_bytes; x++)
            if (frame[y * row_bytes + x] != (uint8_t)(x + y + frame[0])) return 0;
    return 1;
}

static int jpeg_valid(const uint8_t *frame, uint32_t bytes_used) {
    return bytes_used > 2 * JPEG_MARKER_BYTES && frame[0] == 0xFF && frame[1] == 0xD8
        && frame[bytes_used - 2] == 0xFF && frame[bytes_used - 1] == 0xD9;
}

typedef struct {
    int good;
    int bad;
    uint32_t last_sequence;
    struct timeval last_time;
} stream_statistics_t;

static int frame_account(const struct v4l2_buffer *buffer, const uint8_t *frame, const frame_format_t *format, stream_statistics_t *statistics) {
    if (!(buffer->flags & V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC)) return 0;
    if (statistics->good + statistics->bad && buffer->sequence <= statistics->last_sequence) return 0;
    if (timercmp(&buffer->timestamp, &statistics->last_time, <)) return 0;
    statistics->last_sequence = buffer->sequence;
    statistics->last_time = buffer->timestamp;
    int valid = !(buffer->flags & V4L2_BUF_FLAG_ERROR)
             && (format->fourcc == V4L2_PIX_FMT_MJPEG ? jpeg_valid(frame, buffer->bytesused) : yuyv_valid(frame, format, buffer->bytesused));
    if (valid) statistics->good++;
    else statistics->bad++;
    return 1;
}

/* Streams until GOOD_FRAMES frames arrive whole, then drains: DQBUF is EAGAIN with nothing queued and EINVAL after STREAMOFF. */
static int stream_check(int descriptor, const frame_format_t *format) {
    struct v4l2_format set;
    mapping_t mapping;
    stream_statistics_t statistics = { 0 };
    if (format_set(descriptor, format, VIDIOC_S_FMT, &set) != 0 || buffers_map(descriptor, &mapping, BUFFER_COUNT) != 0) return 0;
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event interest = { .events = EPOLLIN };
    int passed = poller >= 0 && epoll_ctl(poller, EPOLL_CTL_ADD, descriptor, &interest) == 0 && stream_switch(descriptor, VIDIOC_STREAMON) == 0;
    struct pollfd first = { descriptor, POLLIN, 0 };
    passed = passed && poll(&first, 1, FRAME_TIMEOUT_MS) == 1 && (first.revents & POLLIN);
    for (int attempt = 0; passed && statistics.good < GOOD_FRAMES && attempt < FRAME_ATTEMPTS; attempt++) {
        struct v4l2_buffer buffer;
        passed = frame_wait(descriptor, poller, &buffer) == 0 && buffer.index < mapping.count
              && frame_account(&buffer, mapping.memory[buffer.index], format, &statistics)
              && (statistics.good == GOOD_FRAMES || request(descriptor, VIDIOC_QBUF, &buffer) == 0);
    }
    struct v4l2_buffer drained = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    while (passed && request(descriptor, VIDIOC_DQBUF, &drained) == 0) {}
    passed = passed && statistics.good == GOOD_FRAMES && errno == EAGAIN;
    passed = stream_switch(descriptor, VIDIOC_STREAMOFF) == 0 && passed;
    passed = passed && request(descriptor, VIDIOC_DQBUF, &drained) != 0 && errno == EINVAL;
    if (!passed) printf("[v4l2-test] %ux%u: %d good, %d bad frames\n", format->width, format->height, statistics.good, statistics.bad);
    if (poller >= 0) close(poller);
    buffers_unmap(descriptor, &mapping);
    return passed;
}

/* A dma-buf fd of buffer 0 maps the same memory as the V4L2 mapping, and keeps it after REQBUFS 0 (orphaned buffer). */
static int export_check(int descriptor) {
    frame_format_t small = { V4L2_PIX_FMT_YUYV, 160, 120 };
    struct v4l2_format set;
    mapping_t mapping;
    if (format_set(descriptor, &small, VIDIOC_S_FMT, &set) != 0 || buffers_map(descriptor, &mapping, 2) != 0) return 0;
    struct v4l2_exportbuffer export = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .index = 0, .flags = O_RDONLY | O_CLOEXEC };
    if (request(descriptor, VIDIOC_EXPBUF, &export) != 0) return 0;
    uint8_t *exported = mmap(NULL, mapping.length[0], PROT_READ, MAP_SHARED, export.fd, 0);
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event interest = { .events = EPOLLIN };
    int passed = exported != MAP_FAILED && epoll_ctl(poller, EPOLL_CTL_ADD, descriptor, &interest) == 0
              && stream_switch(descriptor, VIDIOC_STREAMON) == 0;
    int compared = 0;
    for (int attempt = 0; passed && !compared && attempt < FRAME_ATTEMPTS; attempt++) {
        struct v4l2_buffer buffer;
        passed = frame_wait(descriptor, poller, &buffer) == 0;
        if (passed && buffer.index == 0 && !(buffer.flags & V4L2_BUF_FLAG_ERROR)) {
            compared = memcmp(exported, mapping.memory[0], buffer.bytesused) == 0 && yuyv_valid(exported, &small, buffer.bytesused);
            passed = compared;
        }
        passed = passed && (compared || request(descriptor, VIDIOC_QBUF, &buffer) == 0);
    }
    uint8_t first = exported != MAP_FAILED ? exported[0] : 0;
    stream_switch(descriptor, VIDIOC_STREAMOFF);
    buffers_unmap(descriptor, &mapping);
    struct v4l2_buffer gone = { .index = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    passed = passed && compared && exported[0] == first && request(descriptor, VIDIOC_QUERYBUF, &gone) != 0 && errno == EINVAL;
    if (exported != MAP_FAILED) munmap(exported, mapping.length[0]);
    close(export.fd);
    close(poller);
    return passed;
}

/* Another open file may query but not change the format or the buffers of the queue's owner (Linux vb2 queue owner). */
static int owner_check(int descriptor, const char *path) {
    mapping_t mapping;
    int other = open(path, O_RDWR | O_CLOEXEC);
    if (other < 0) return 0;
    if (buffers_map(descriptor, &mapping, 2) != 0) {
        buffers_unmap(descriptor, &mapping);
        close(other);
        return 0;
    }
    frame_format_t small = { V4L2_PIX_FMT_YUYV, 160, 120 };
    struct v4l2_format format;
    struct v4l2_capability capability;
    struct v4l2_requestbuffers buffers = { .count = 1, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    int passed = format_set(other, &small, VIDIOC_S_FMT, &format) != 0 && errno == EBUSY
              && request(other, VIDIOC_REQBUFS, &buffers) != 0 && errno == EBUSY && request(other, VIDIOC_QUERYCAP, &capability) == 0;
    buffers_unmap(descriptor, &mapping);
    close(other);
    return passed;
}

/* ── Concurrency ──────────────────────────────────────────────────────── */

typedef struct {
    int descriptor;
    int stop;
    int errors;
} race_t;

/* Controls must always work; QUERYBUF and mmap may see no buffers (EINVAL) while the main thread reallocates them. */
static void *race_hammer(void *argument) {
    race_t *race = argument;
    for (uint32_t round = 0; !__atomic_load_n(&race->stop, __ATOMIC_RELAXED); round++) {
        struct v4l2_control brightness = { V4L2_CID_BRIGHTNESS, (int32_t)(round % 64) };
        int32_t value;
        int passed = request(race->descriptor, VIDIOC_S_CTRL, &brightness) == 0
                  && control_value(race->descriptor, V4L2_CID_BRIGHTNESS, &value) == 0 && value >= 0 && value < 64;
        struct v4l2_buffer buffer = { .index = round % BUFFER_COUNT, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (request(race->descriptor, VIDIOC_QUERYBUF, &buffer) == 0) {
            void *mapped = mmap(NULL, buffer.length, PROT_READ, MAP_SHARED, race->descriptor, buffer.m.offset);
            if (mapped != MAP_FAILED) munmap(mapped, buffer.length);
            else passed = passed && errno == EINVAL;
        } else passed = passed && errno == EINVAL;
        struct pollfd entry = { race->descriptor, POLLIN, 0 };
        passed = passed && poll(&entry, 1, 0) >= 0;
        if (!passed) __atomic_add_fetch(&race->errors, 1, __ATOMIC_RELAXED);
        usleep(RACE_PAUSE_MICROSECONDS);
    }
    return NULL;
}

/* A whole stream_check (S_FMT, REQBUFS, mmap, streaming, REQBUFS 0) while other threads use the same file: no file lock serializes them. */
static int race_check(int descriptor) {
    race_t race = { .descriptor = descriptor };
    pthread_t threads[RACE_THREADS];
    int started = 0;
    while (started < RACE_THREADS && pthread_create(&threads[started], NULL, race_hammer, &race) == 0) started++;
    frame_format_t small = { V4L2_PIX_FMT_YUYV, 160, 120 };
    int passed = started == RACE_THREADS && stream_check(descriptor, &small);
    __atomic_store_n(&race.stop, 1, __ATOMIC_RELAXED);
    for (int index = 0; index < started; index++) pthread_join(threads[index], NULL);
    if (!passed || race.errors) printf("[v4l2-test] race: %d threads, %d failed calls\n", started, race.errors);
    return passed && race.errors == 0;
}

/* ── Cameras ──────────────────────────────────────────────────────────── */

static int camera_open(const camera_t *camera) { return open(camera->path, O_RDWR | O_NONBLOCK | O_CLOEXEC); }

static void camera_checks(const camera_t *camera) {
    int descriptor = camera_open(camera);
    report(camera->check, "QUERYCAP", descriptor >= 0 && capability_check(descriptor, camera), "QUERYCAP driver, card, bus or capabilities");
    report(camera->check, "FORMATS", formats_check(descriptor, 2), "ENUM_FMT, ENUM_FRAMESIZES or ENUM_FRAMEINTERVALS");
    report(camera->check, "FORMAT", format_check(descriptor), "TRY_FMT, G_FMT, S_FMT, S_PARM or G_PARM");
    report(camera->check, "CONTROLS", controls_check(descriptor), "processing unit controls");
    frame_format_t small = { V4L2_PIX_FMT_YUYV, 160, 120 }, large = { V4L2_PIX_FMT_YUYV, 320, 240 }, jpeg = { V4L2_PIX_FMT_MJPEG, 160, 120 };
    report(camera->check, "STREAM-YUYV-160", stream_check(descriptor, &small), "160x120 YUYV frames");
    report(camera->check, "STREAM-YUYV-320", stream_check(descriptor, &large), "320x240 YUYV frames");
    report(camera->check, "STREAM-MJPEG", stream_check(descriptor, &jpeg), "MJPEG frames");
    report(camera->check, "EXPBUF", export_check(descriptor), "dma-buf export");
    report(camera->check, "OWNER", owner_check(descriptor, camera->path), "a second open file changed the owner's queue");
    report(camera->check, "RACE", descriptor >= 0 && race_check(descriptor), "controls, QUERYBUF, mmap or poll from other threads while streaming");
    if (descriptor >= 0) close(descriptor);
}

/* Streams until the unplug: the blocked wait ends with an error, poll reports POLLERR, ioctls fail with ENODEV, the node goes. */
static int stream_until_unplug(const camera_t *camera, int ready) {
    int descriptor = camera_open(camera);
    frame_format_t small = { V4L2_PIX_FMT_YUYV, 160, 120 };
    struct v4l2_format format;
    mapping_t mapping;
    if (descriptor < 0 || format_set(descriptor, &small, VIDIOC_S_FMT, &format) != 0 || buffers_map(descriptor, &mapping, BUFFER_COUNT) != 0) return 0;
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event interest = { .events = EPOLLIN };
    if (epoll_ctl(poller, EPOLL_CTL_ADD, descriptor, &interest) != 0 || stream_switch(descriptor, VIDIOC_STREAMON) != 0) return 0;
    struct v4l2_buffer buffer;
    if (frame_wait(descriptor, poller, &buffer) != 0 || write(ready, "r", 1) != 1) return 0;
    int failed = 0;
    for (time_t deadline = time(NULL) + UNPLUG_SECONDS; !failed && time(NULL) < deadline;)
        failed = request(descriptor, VIDIOC_QBUF, &buffer) != 0 || (frame_wait(descriptor, poller, &buffer) != 0 && errno != ETIMEDOUT);
    int error_seen = failed && (errno == ENODEV || errno == EIO);
    struct pollfd gone = { descriptor, POLLIN, 0 };
    struct v4l2_capability capability;
    int poll_error = poll(&gone, 1, 0) == 1 && (gone.revents & POLLERR);
    int no_device = request(descriptor, VIDIOC_QUERYCAP, &capability) != 0 && errno == ENODEV;
    struct stat status;
    int node_gone = 0;
    for (int tenth = 0; !node_gone && tenth < NODE_GONE_SECONDS * 10; tenth++) {
        node_gone = stat(camera->path, &status) != 0 && errno == ENOENT;
        if (!node_gone) usleep(100000);
    }
    volatile uint8_t still_mapped = ((uint8_t *)mapping.memory[0])[0];
    (void)still_mapped;
    if (!(error_seen && poll_error && no_device && node_gone))
        printf("[v4l2-test] %s unplug: error %d, POLLERR %d, ENODEV %d, node gone %d\n", camera->card, error_seen, poll_error, no_device, node_gone);
    buffers_unmap(descriptor, &mapping);
    close(poller);
    close(descriptor);
    return error_seen && poll_error && no_device && node_gone;
}

static void unplug_check(const camera_t *cameras, int count) {
    int ready[2];
    pid_t children[CAMERA_COUNT];
    if (pipe(ready) != 0) return;
    for (int index = 0; index < count; index++) {
        children[index] = fork();
        if (children[index] == 0) {
            close(ready[0]);
            _exit(stream_until_unplug(&cameras[index], ready[1]) ? 0 : 1);
        }
    }
    close(ready[1]);
    char byte;
    int started = 0;
    while (started < count && read(ready[0], &byte, 1) == 1) started++;
    close(ready[0]);
    printf("OCARINA-V4L2-UNPLUG-READY\n");
    fflush(stdout);
    for (int index = 0; index < count; index++) {
        int status = 0;
        waitpid(children[index], &status, 0);
        report(cameras[index].check, "UNPLUG", WIFEXITED(status) && WEXITSTATUS(status) == 0, "unplug while streaming");
    }
}

/* Every expected camera's node by its card name; returns how many were found. */
static int cameras_find(camera_t *cameras, int count) {
    int found = 0;
    for (int index = 0; index < count; index++) cameras[index].path[0] = 0;
    for (int number = 0; number < VIDEO_MAXIMUM; number++) {
        char path[PATH_LENGTH];
        snprintf(path, sizeof(path), "/dev/video%d", number);
        int descriptor = open(path, O_RDWR | O_CLOEXEC);
        struct v4l2_capability capability;
        int queried = descriptor >= 0 && request(descriptor, VIDIOC_QUERYCAP, &capability) == 0;
        if (descriptor >= 0) close(descriptor);
        for (int index = 0; queried && index < count; index++) {
            if (strcmp((char *)capability.card, cameras[index].card) != 0) continue;
            snprintf(cameras[index].path, sizeof(cameras[index].path), "%s", path);
            found++;
        }
    }
    return found;
}

/* A real camera: capabilities, its first format streamed at the current size, and its controls listed. */
static int real_camera(const char *path) {
    camera_t camera = { "", "CAMERA", "" };
    snprintf(camera.path, sizeof(camera.path), "%s", path);
    int descriptor = camera_open(&camera);
    struct v4l2_capability capability;
    report(camera.check, "QUERYCAP", descriptor >= 0 && request(descriptor, VIDIOC_QUERYCAP, &capability) == 0
           && (capability.device_caps & V4L2_CAP_STREAMING), "QUERYCAP");
    struct v4l2_format format = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    struct v4l2_queryctrl query = { .id = V4L2_CTRL_FLAG_NEXT_CTRL };
    while (request(descriptor, VIDIOC_QUERYCTRL, &query) == 0) {
        printf("[v4l2-test] control %s: %d..%d, default %d\n", (char *)query.name, query.minimum, query.maximum, query.default_value);
        query.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }
    mapping_t mapping = { 0 };
    int streamed = request(descriptor, VIDIOC_G_FMT, &format) == 0 && buffers_map(descriptor, &mapping, BUFFER_COUNT) == 0
                && stream_switch(descriptor, VIDIOC_STREAMON) == 0;
    struct pollfd frame = { descriptor, POLLIN, 0 };
    struct v4l2_buffer buffer = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    streamed = streamed && poll(&frame, 1, FRAME_TIMEOUT_MS) == 1 && request(descriptor, VIDIOC_DQBUF, &buffer) == 0 && buffer.bytesused;
    report(camera.check, "STREAM", streamed, "the first frame of the current format");
    stream_switch(descriptor, VIDIOC_STREAMOFF);
    buffers_unmap(descriptor, &mapping);
    return failures == 0 ? 0 : 1;
}

int main(int argument_count, char **arguments) {
    if (argument_count > 1) return real_camera(arguments[1]);
    camera_t cameras[CAMERA_COUNT] = {
        { "UvcCamera Isochronous", "ISOCHRONOUS", "" }, { "UvcCamera Bulk", "BULK", "" }, { "UvcCamera Invalid", "INVALID", "" },
    };
    int found = 0;
    for (int second = 0; second < WAIT_SECONDS && found < CAMERA_COUNT; second++) {
        sleep(1);
        found = cameras_find(cameras, CAMERA_COUNT);
    }
    if (found == CAMERA_COUNT) {
        camera_checks(&cameras[0]);
        camera_checks(&cameras[1]);
        int descriptor = camera_open(&cameras[2]);
        report(cameras[2].check, "FORMATS", descriptor >= 0 && formats_check(descriptor, 1), "the frame without a size was not skipped");
        if (descriptor >= 0) close(descriptor);
        unplug_check(cameras, 2);
    } else {
        report("CAMERAS", "FOUND", 0, "the three usb-redir cameras did not all appear");
    }
    printf("OCARINA-V4L2-TEST-DONE %d failures\n", failures);
    fflush(stdout);
    for (;;) pause();
}
