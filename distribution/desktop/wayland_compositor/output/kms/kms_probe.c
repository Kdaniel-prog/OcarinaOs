/* distribution/desktop/wayland_compositor/output/kms/kms_probe.c — finds the display path: connected connector, preferred mode, CRTC, planes and their properties. */
#include "kms.h"
#include <stdio.h>
#include <string.h>

#define KMS_OBJECT_LIMIT    32    /* connectors, CRTCs or planes of one card */
#define KMS_MODE_LIMIT      128   /* modes of one connector; EDIDs list far fewer */
#define KMS_ENCODER_LIMIT   16
#define KMS_PROPERTY_LIMIT  64
#define PLANE_TYPE_PRIMARY  1     /* Linux DRM_PLANE_TYPE_PRIMARY and CURSOR */
#define PLANE_TYPE_CURSOR   2

typedef struct {
    uint32_t connectors[KMS_OBJECT_LIMIT], crtcs[KMS_OBJECT_LIMIT];
    uint32_t connector_count, crtc_count;
} kms_resources_t;

typedef struct {
    struct drm_mode_get_connector info;
    struct drm_mode_modeinfo      modes[KMS_MODE_LIMIT];
    uint32_t                      encoders[KMS_ENCODER_LIMIT];
} kms_connector_t;

typedef struct {
    const char *name;
    uint32_t   *id;
} kms_property_wanted_t;

/* Linux copies an array only when it fits, and returns the real count either way. */
static int resources_read(int card, kms_resources_t *resources) {
    struct drm_mode_card_res request = {
        .connector_id_ptr = (uintptr_t)resources->connectors, .crtc_id_ptr = (uintptr_t)resources->crtcs,
        .count_connectors = KMS_OBJECT_LIMIT, .count_crtcs = KMS_OBJECT_LIMIT,
    };
    if (kms_ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &request) || request.count_connectors > KMS_OBJECT_LIMIT ||
        request.count_crtcs > KMS_OBJECT_LIMIT) return -1;
    resources->connector_count = request.count_connectors;
    resources->crtc_count = request.count_crtcs;
    return 0;
}

static int connector_read(int card, uint32_t connector_id, kms_connector_t *connector) {
    connector->info = (struct drm_mode_get_connector){
        .connector_id = connector_id, .modes_ptr = (uintptr_t)connector->modes, .count_modes = KMS_MODE_LIMIT,
        .encoders_ptr = (uintptr_t)connector->encoders, .count_encoders = KMS_ENCODER_LIMIT,
    };
    if (kms_ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &connector->info)) return -1;
    return connector->info.count_modes <= KMS_MODE_LIMIT && connector->info.count_encoders <= KMS_ENCODER_LIMIT ? 0 : -1;
}

static const struct drm_mode_modeinfo *mode_preferred(const kms_connector_t *connector) {
    for (uint32_t index = 0; index < connector->info.count_modes; index++)
        if (connector->modes[index].type & DRM_MODE_TYPE_PREFERRED) return &connector->modes[index];
    return &connector->modes[0];
}

static int crtc_index_of(const kms_resources_t *resources, uint32_t crtc_id) {
    for (uint32_t index = 0; index < resources->crtc_count; index++)
        if (resources->crtcs[index] == crtc_id) return (int)index;
    return -1;
}

/* The CRTC an encoder already drives (what the firmware lit), else the first one it can drive. */
static int crtc_choose(int card, const kms_connector_t *connector, const kms_resources_t *resources) {
    int fallback = -1;
    for (uint32_t index = 0; index < connector->info.count_encoders; index++) {
        struct drm_mode_get_encoder encoder = { .encoder_id = connector->encoders[index] };
        if (kms_ioctl(card, DRM_IOCTL_MODE_GETENCODER, &encoder)) continue;
        int current = encoder.crtc_id ? crtc_index_of(resources, encoder.crtc_id) : -1;
        if (current >= 0 && (encoder.possible_crtcs & (1U << current))) return current;
        for (uint32_t crtc = 0; crtc < resources->crtc_count && fallback < 0; crtc++)
            if (encoder.possible_crtcs & (1U << crtc)) fallback = (int)crtc;
    }
    return fallback;
}

static uint32_t properties_read(int card, uint32_t object, uint32_t *ids, uint64_t *values) {
    struct drm_mode_obj_get_properties request = {
        .props_ptr = (uintptr_t)ids, .prop_values_ptr = (uintptr_t)values, .count_props = KMS_PROPERTY_LIMIT, .obj_id = object,
    };
    if (kms_ioctl(card, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &request) || request.count_props > KMS_PROPERTY_LIMIT) return 0;
    return request.count_props;
}

/* Fills the ids of the wanted properties by name; returns how many were found. */
static unsigned properties_find(int card, uint32_t object, const kms_property_wanted_t *wanted, unsigned wanted_count) {
    uint32_t ids[KMS_PROPERTY_LIMIT];
    uint64_t values[KMS_PROPERTY_LIMIT];
    uint32_t count = properties_read(card, object, ids, values);
    unsigned found = 0;
    for (uint32_t index = 0; index < count; index++) {
        struct drm_mode_get_property property = { .prop_id = ids[index] };
        if (kms_ioctl(card, DRM_IOCTL_MODE_GETPROPERTY, &property)) continue;
        for (unsigned name = 0; name < wanted_count; name++)
            if (strcmp(property.name, wanted[name].name) == 0) { *wanted[name].id = ids[index]; found++; }
    }
    return found;
}

static uint64_t plane_type(int card, uint32_t plane) {
    uint32_t ids[KMS_PROPERTY_LIMIT];
    uint64_t values[KMS_PROPERTY_LIMIT];
    uint32_t count = properties_read(card, plane, ids, values);
    for (uint32_t index = 0; index < count; index++) {
        struct drm_mode_get_property property = { .prop_id = ids[index] };
        if (kms_ioctl(card, DRM_IOCTL_MODE_GETPROPERTY, &property) == 0 && strcmp(property.name, "type") == 0) return values[index];
    }
    return UINT64_MAX;
}

/* Every geometry property must exist; the hotspot is optional (only virtual GPUs have it). */
static int plane_properties_find(int card, kms_plane_t *plane) {
    kms_plane_properties_t *properties = &plane->properties;
    const kms_property_wanted_t wanted[] = {
        { "FB_ID", &properties->framebuffer }, { "CRTC_ID", &properties->crtc },
        { "SRC_X", &properties->source_x }, { "SRC_Y", &properties->source_y },
        { "SRC_W", &properties->source_width }, { "SRC_H", &properties->source_height },
        { "CRTC_X", &properties->crtc_x }, { "CRTC_Y", &properties->crtc_y },
        { "CRTC_W", &properties->crtc_width }, { "CRTC_H", &properties->crtc_height },
        { "HOTSPOT_X", &properties->hotspot_x }, { "HOTSPOT_Y", &properties->hotspot_y },
    };
    enum { GEOMETRY_PROPERTIES = 10 };
    *properties = (kms_plane_properties_t){ 0 };
    unsigned found = properties_find(card, plane->id, wanted, sizeof(wanted) / sizeof(wanted[0]));
    unsigned hotspots = (properties->hotspot_x != 0) + (properties->hotspot_y != 0);
    return found - hotspots == GEOMETRY_PROPERTIES ? 0 : -1;
}

/* The first primary and the first cursor plane that can show on the CRTC (atomic clients see every plane). */
static int planes_choose(int card, kms_pipe_t *pipe) {
    uint32_t planes[KMS_OBJECT_LIMIT];
    struct drm_mode_get_plane_res resources = { .plane_id_ptr = (uintptr_t)planes, .count_planes = KMS_OBJECT_LIMIT };
    if (kms_ioctl(card, DRM_IOCTL_MODE_GETPLANERESOURCES, &resources) || resources.count_planes > KMS_OBJECT_LIMIT) return -1;
    pipe->primary.id = pipe->cursor.id = 0;
    for (uint32_t index = 0; index < resources.count_planes; index++) {
        struct drm_mode_get_plane plane = { .plane_id = planes[index] };
        if (kms_ioctl(card, DRM_IOCTL_MODE_GETPLANE, &plane) || !(plane.possible_crtcs & (1U << pipe->crtc_index))) continue;
        uint64_t type = plane_type(card, planes[index]);
        if (type == PLANE_TYPE_PRIMARY && !pipe->primary.id) pipe->primary.id = planes[index];
        if (type == PLANE_TYPE_CURSOR && !pipe->cursor.id) pipe->cursor.id = planes[index];
    }
    if (!pipe->primary.id || plane_properties_find(card, &pipe->primary) < 0) return -1;
    if (pipe->cursor.id && plane_properties_find(card, &pipe->cursor) < 0) pipe->cursor.id = 0;
    return 0;
}

static int pipe_properties_find(int card, kms_pipe_t *pipe) {
    const kms_property_wanted_t connector[] = { { "CRTC_ID", &pipe->connector_crtc_property } };
    const kms_property_wanted_t crtc[] = { { "MODE_ID", &pipe->crtc_mode_property }, { "ACTIVE", &pipe->crtc_active_property } };
    if (properties_find(card, pipe->connector_id, connector, 1) != 1 || properties_find(card, pipe->crtc_id, crtc, 2) != 2) return -1;
    return planes_choose(card, pipe);
}

typedef struct {
    int              card;
    int              atomic;             /* the client asked for atomic commits: the pipe needs planes */
    kms_resources_t  resources;
} kms_probe_t;

/* A connected connector with at least one mode, and a CRTC (with planes, for atomic commits) to drive it. */
static int pipe_from_connector(const kms_probe_t *probe, uint32_t connector_id, kms_pipe_t *pipe) {
    static kms_connector_t connector;   /* 9 KiB of modes: kept off the stack */
    if (connector_read(probe->card, connector_id, &connector) < 0 || connector.info.connection != KMS_CONNECTOR_CONNECTED ||
        connector.info.count_modes == 0) return -1;
    int crtc = crtc_choose(probe->card, &connector, &probe->resources);
    if (crtc < 0) return -1;
    *pipe = (kms_pipe_t){ .connector_id = connector_id, .connector_type = connector.info.connector_type,
                          .connector_type_id = connector.info.connector_type_id, .crtc_id = probe->resources.crtcs[crtc],
                          .crtc_index = (uint32_t)crtc, .mode = *mode_preferred(&connector) };
    return probe->atomic ? pipe_properties_find(probe->card, pipe) : 0;
}

/* A laptop's own panel, the way Mutter tells it apart (meta_output_is_laptop_panel). */
int kms_pipe_is_internal(const kms_pipe_t *pipe) {
    return pipe->connector_type == DRM_MODE_CONNECTOR_eDP || pipe->connector_type == DRM_MODE_CONNECTOR_LVDS ||
           pipe->connector_type == DRM_MODE_CONNECTOR_DSI;
}

/* The built-in panel first, else the first connected display. */
int kms_pipe_choose(int card, int atomic, kms_pipe_t *pipe) {
    kms_probe_t probe = { .card = card, .atomic = atomic };
    if (resources_read(card, &probe.resources) < 0) return -1;
    int found = 0;
    for (uint32_t index = 0; index < probe.resources.connector_count; index++) {
        kms_pipe_t candidate;
        if (pipe_from_connector(&probe, probe.resources.connectors[index], &candidate) < 0) continue;
        if (!found || kms_pipe_is_internal(&candidate)) *pipe = candidate;
        found = 1;
        if (kms_pipe_is_internal(&candidate)) return 0;
    }
    return found ? 0 : -1;
}
