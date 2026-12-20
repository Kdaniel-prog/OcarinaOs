/* distribution/desktop/wayland_compositor/output/kms/kms_hotplug.c — display hot-plug: a DRM change uevent reprobes the connectors. */
#include "kms.h"
#include <linux/netlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define UEVENT_GROUP_KERNEL 1      /* kernel uevents, not udev's rebroadcasts */
#define UEVENT_BUFFER_SIZE  2048

/* A uevent is "action@path" and then KEY=value fields, each ended by a NUL. */
static int uevent_is_drm_hotplug(const char *message, size_t length) {
    int drm = 0, hotplug = 0;
    for (size_t offset = 0; offset < length; offset += strlen(message + offset) + 1) {
        if (strcmp(message + offset, "SUBSYSTEM=drm") == 0) drm = 1;
        if (strcmp(message + offset, "HOTPLUG=1") == 0) hotplug = 1;
    }
    return drm && hotplug;
}

static int pipe_same(const kms_pipe_t *first, const kms_pipe_t *second) {
    return first->connector_id == second->connector_id && first->crtc_id == second->crtc_id &&
           memcmp(&first->mode, &second->mode, sizeof(first->mode)) == 0;
}

static void display_disconnected(kms_device_t *device) {
    if (!device->connected) return;
    fprintf(stderr, "[wayland] KMS: no display connected\n");
    device->connected = 0;
}

static void mode_blob_destroy(kms_device_t *device) {
    if (!device->mode_blob) return;
    struct drm_mode_destroy_blob destroy = { .blob_id = device->mode_blob };
    kms_ioctl(device->card, DRM_IOCTL_MODE_DESTROYPROPBLOB, &destroy);
    device->mode_blob = 0;
}

/* Another display or mode: a new buffer when the size changed, then a modeset with the next frame. */
static void display_connected(kms_device_t *device, const kms_pipe_t *pipe) {
    int resized = pipe->mode.hdisplay != device->pipe.mode.hdisplay || pipe->mode.vdisplay != device->pipe.mode.vdisplay;
    device->modeset_needed = 1;   /* nothing (a cursor move) is committed to the old pipe meanwhile */
    mode_blob_destroy(device);
    device->pipe = *pipe;
    kms_output_mode_apply(device);
    if (resized) {
        kms_buffers_destroy(device);
        if (kms_buffers_create(device) < 0) {
            fprintf(stderr, "[wayland] KMS: no memory for a %ux%u screen\n", pipe->mode.hdisplay, pipe->mode.vdisplay);
            device->connected = 0;
            return;
        }
        output_resize(device->compositor, pipe->mode.hdisplay, pipe->mode.vdisplay);
    }
    device->connected = 1;
    kms_display_restart(device);
}

static void connectors_reprobe(kms_device_t *device) {
    kms_pipe_t pipe;
    if (kms_pipe_choose(device->card, device->atomic, &pipe) < 0) { display_disconnected(device); return; }
    if (device->connected && pipe_same(&pipe, &device->pipe)) return;
    display_connected(device, &pipe);
}

static int uevent_readable(int socket, uint32_t mask, void *data) {
    (void)mask;
    char message[UEVENT_BUFFER_SIZE];
    ssize_t length;
    int hotplug = 0;
    while ((length = recv(socket, message, sizeof(message) - 1, 0)) > 0) {
        message[length] = '\0';
        hotplug |= uevent_is_drm_hotplug(message, (size_t)length);
    }
    if (!hotplug) return 0;
    kms_device_t *device = data;
    if (!device->master) kms_master_regain(device);
    connectors_reprobe(device);
    return 0;
}

int kms_hotplug_initialize(kms_device_t *device) {
    int socket_descriptor = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (socket_descriptor < 0) return -1;
    struct sockaddr_nl address = { .nl_family = AF_NETLINK, .nl_groups = UEVENT_GROUP_KERNEL };
    if (bind(socket_descriptor, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        !wl_event_loop_add_fd(device->compositor->loop, socket_descriptor, WL_EVENT_READABLE, uevent_readable, device)) {
        close(socket_descriptor);
        return -1;
    }
    return 0;
}
