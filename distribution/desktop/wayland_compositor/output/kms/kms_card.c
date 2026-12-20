/* distribution/desktop/wayland_compositor/output/kms/kms_card.c — picks the card that drives the screen: on a laptop with two GPUs, the one whose connector has the display (docs/desktop/compositor.md#output). */
#include "kms.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DRI_DIRECTORY        "/dev/dri"
#define CARD_PREFIX          "card"
#define FIRMWARE_DRIVER_NAME "simpledrm"   /* our firmware scanout, named like Linux's */
#define DRIVER_NAME_SIZE     32
#define DECIMAL              10

typedef struct {
    int        card;                        /* the open descriptor, -1: none */
    int        atomic;
    long       number;                      /* N of /dev/dri/cardN */
    kms_pipe_t pipe;
    char       driver[DRIVER_NAME_SIZE];
} card_candidate_t;

/* Linux's connector names (drm_connector_enum_list), indexed by DRM_MODE_CONNECTOR_*. */
static const char *const connector_names[] = {
    "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS", "Component", "DIN", "DP",
    "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI", "Writeback", "SPI", "USB",
};

static const char *connector_name(uint32_t type) {
    return type < sizeof(connector_names) / sizeof(connector_names[0]) ? connector_names[type] : "Unknown";
}

/* "card12" gives 12; render nodes, control nodes and other names give -1. */
static long card_number(const char *name) {
    size_t prefix = strlen(CARD_PREFIX);
    if (strncmp(name, CARD_PREFIX, prefix) != 0 || name[prefix] < '0' || name[prefix] > '9') return -1;
    char *end;
    long number = strtol(name + prefix, &end, DECIMAL);
    return *end ? -1 : number;
}

static int client_capability_set(int card, uint64_t which) {
    struct drm_set_client_cap request = { .capability = which, .value = 1 };
    return kms_ioctl(card, DRM_IOCTL_SET_CLIENT_CAP, &request) == 0;
}

/* Opens the card and finds its display path; the firmware scanout counts only when accept_firmware is set. */
static int card_probe(card_candidate_t *candidate, int accept_firmware) {
    char path[KMS_PATH_SIZE];
    snprintf(path, sizeof(path), DRI_DIRECTORY "/" CARD_PREFIX "%ld", candidate->number);
    candidate->card = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (candidate->card < 0) return -1;
    memset(candidate->driver, 0, sizeof(candidate->driver));
    struct drm_version version = { .name_len = sizeof(candidate->driver) - 1, .name = candidate->driver };
    int usable = kms_ioctl(candidate->card, DRM_IOCTL_VERSION, &version) == 0 &&
                 (accept_firmware || strcmp(candidate->driver, FIRMWARE_DRIVER_NAME) != 0) &&
                 kms_capability(candidate->card, DRM_CAP_DUMB_BUFFER, 0);
    if (usable) {
        candidate->atomic = client_capability_set(candidate->card, DRM_CLIENT_CAP_ATOMIC);
        if (candidate->atomic) client_capability_set(candidate->card, DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT);
        usable = kms_pipe_choose(candidate->card, candidate->atomic, &candidate->pipe) == 0;
    }
    if (usable) return 0;
    close(candidate->card);
    return -1;
}

/* A built-in panel wins over an external display; among equals the lowest card number. */
static int candidate_better(const card_candidate_t *candidate, const card_candidate_t *best) {
    if (best->card < 0) return 1;
    int internal = kms_pipe_is_internal(&candidate->pipe), best_internal = kms_pipe_is_internal(&best->pipe);
    return internal != best_internal ? internal : candidate->number < best->number;
}

int kms_card_choose(kms_device_t *device, int accept_firmware) {
    DIR *directory = opendir(DRI_DIRECTORY);
    if (!directory) return -1;
    card_candidate_t best = { .card = -1 };
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        card_candidate_t candidate = { .number = card_number(entry->d_name) };
        if (candidate.number < 0 || card_probe(&candidate, accept_firmware) < 0) continue;
        if (!candidate_better(&candidate, &best)) { close(candidate.card); continue; }
        if (best.card >= 0) close(best.card);
        best = candidate;
    }
    closedir(directory);
    if (best.card < 0) return -1;
    device->card = best.card;
    device->atomic = best.atomic;
    device->pipe = best.pipe;
    snprintf(device->path, sizeof(device->path), DRI_DIRECTORY "/" CARD_PREFIX "%ld", best.number);
    snprintf(device->output_name, sizeof(device->output_name), "%s (KMS)", device->path);
    fprintf(stderr, "[wayland] KMS: %s (%s) drives the screen: %s-%u connected\n", device->path, best.driver,
            connector_name(best.pipe.connector_type), best.pipe.connector_type_id);
    return 0;
}
