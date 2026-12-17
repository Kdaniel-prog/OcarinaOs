/* kernel/drm/drm_uapi.h — Linux DRM UAPI subset (drm.h, drm_mode.h, virtgpu_drm.h); layouts and numbers must match Linux exactly. */
#pragma once
#include <stdint.h>

/* ioctl number encoding (asm-generic/ioctl.h) */
#define DRM_IOCTL_TYPE_SHIFT       8
#define DRM_IOCTL_SIZE_SHIFT       16
#define DRM_IOCTL_DIRECTION_SHIFT  30
#define DRM_IOCTL_NUMBER_MASK      0xFF
#define DRM_IOCTL_SIZE_MASK        0x3FFF
#define DRM_IOCTL_DIRECTION_WRITE  1U   /* _IOC_WRITE: userspace writes, kernel reads */
#define DRM_IOCTL_DIRECTION_READ   2U   /* _IOC_READ: kernel writes back */
#define DRM_IOCTL_BASE             'd'
#define DRM_COMMAND_BASE           0x40
#define DRM_IOCTL_NR(request)      ((request) & DRM_IOCTL_NUMBER_MASK)
#define DRM_IOCTL_SIZE(request)    (((request) >> DRM_IOCTL_SIZE_SHIFT) & DRM_IOCTL_SIZE_MASK)
#define DRM_IOCTL_DIRECTION(request) ((request) >> DRM_IOCTL_DIRECTION_SHIFT)
#define DRM_IOC(direction, number, size) \
    (((uint32_t)(direction) << DRM_IOCTL_DIRECTION_SHIFT) | ((uint32_t)(size) << DRM_IOCTL_SIZE_SHIFT) | \
     ((uint32_t)DRM_IOCTL_BASE << DRM_IOCTL_TYPE_SHIFT) | (uint32_t)(number))
#define DRM_IO(number)          DRM_IOC(0, number, 0)
#define DRM_IOR(number, type)   DRM_IOC(DRM_IOCTL_DIRECTION_READ, number, sizeof(type))
#define DRM_IOW(number, type)   DRM_IOC(DRM_IOCTL_DIRECTION_WRITE, number, sizeof(type))
#define DRM_IOWR(number, type)  DRM_IOC(DRM_IOCTL_DIRECTION_WRITE | DRM_IOCTL_DIRECTION_READ, number, sizeof(type))

/* ── drm.h ──────────────────────────────────────────────────────────────── */
struct drm_version {
    int32_t  version_major;
    int32_t  version_minor;
    int32_t  version_patchlevel;
    uint64_t name_len;
    uint64_t name;
    uint64_t date_len;
    uint64_t date;
    uint64_t desc_len;
    uint64_t desc;
};

struct drm_gem_close { uint32_t handle; uint32_t pad; };
struct drm_get_cap { uint64_t capability; uint64_t value; };
struct drm_set_client_cap { uint64_t capability; uint64_t value; };
struct drm_prime_handle { uint32_t handle; uint32_t flags; int32_t fd; };
struct drm_auth { uint32_t magic; };
struct drm_mode_create_lease { uint64_t object_ids; uint32_t object_count; uint32_t flags; uint32_t lessee_id; uint32_t fd; };
struct drm_mode_list_lessees { uint32_t count_lessees; uint32_t pad; uint64_t lessees_ptr; };
struct drm_mode_get_lease { uint32_t count_objects; uint32_t pad; uint64_t objects_ptr; };
struct drm_mode_revoke_lease { uint32_t lessee_id; };

struct drm_event { uint32_t type; uint32_t length; };
struct drm_event_vblank {
    struct drm_event base;
    uint64_t user_data;
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint32_t sequence;
    uint32_t crtc_id;
};
#define DRM_EVENT_VBLANK 1
#define DRM_VBLANK_RELATIVE 1U
#define DRM_VBLANK_EVENT 0x04000000U
#define DRM_VBLANK_NEXTONMISS 0x10000000U
#define DRM_VBLANK_SECONDARY 0x20000000U
#define DRM_VBLANK_HIGH_CRTC_MASK 0x0000003eU
#define DRM_VBLANK_HIGH_CRTC_SHIFT 1
union drm_wait_vblank {
    struct { uint32_t type, sequence; uint64_t signal; } request;
    struct { uint32_t type, sequence; int64_t tval_sec, tval_usec; } reply;
};
#define DRM_MODE_CURSOR_BO 1U
#define DRM_MODE_CURSOR_MOVE 2U
struct drm_mode_cursor {
    uint32_t flags, crtc_id;
    int32_t x, y;
    uint32_t width, height, handle;
};
struct drm_mode_cursor2 {
    uint32_t flags, crtc_id;
    int32_t x, y;
    uint32_t width, height, handle;
    int32_t hot_x, hot_y;
};
#define DRM_IOCTL_WAIT_VBLANK DRM_IOWR(0x3a, union drm_wait_vblank)
struct drm_mode_closefb { uint32_t fb_id, pad; };
#define DRM_IOCTL_MODE_CLOSEFB DRM_IOWR(0xd0, struct drm_mode_closefb)
#define DRM_IOCTL_MODE_CURSOR DRM_IOWR(0xa3, struct drm_mode_cursor)
#define DRM_IOCTL_MODE_CURSOR2 DRM_IOWR(0xbb, struct drm_mode_cursor2)
#define DRM_EVENT_FLIP_COMPLETE 0x02

#define DRM_CAP_DUMB_BUFFER           0x1
#define DRM_CAP_VBLANK_HIGH_CRTC      0x2
#define DRM_CAP_DUMB_PREFERRED_DEPTH  0x3
#define DRM_CAP_DUMB_PREFER_SHADOW    0x4
#define DRM_CAP_PRIME                 0x5
#define DRM_CAP_TIMESTAMP_MONOTONIC   0x6
#define DRM_CAP_ASYNC_PAGE_FLIP       0x7
#define DRM_CAP_CURSOR_WIDTH          0x8
#define DRM_CAP_CURSOR_HEIGHT         0x9
#define DRM_CAP_ADDFB2_MODIFIERS      0x10
#define DRM_CAP_PAGE_FLIP_TARGET      0x11
#define DRM_CAP_CRTC_IN_VBLANK_EVENT  0x12
#define DRM_CAP_SYNCOBJ               0x13
#define DRM_CAP_SYNCOBJ_TIMELINE      0x14
#define DRM_PRIME_CAP_IMPORT          0x1
#define DRM_PRIME_CAP_EXPORT          0x2

#define DRM_CLIENT_CAP_STEREO_3D            1
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES     2
#define DRM_CLIENT_CAP_ATOMIC               3
#define DRM_CLIENT_CAP_ASPECT_RATIO         4
#define DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT 6

#define DRM_CLOEXEC  02000000
#define DRM_RDWR     02

/* ── drm_mode.h ─────────────────────────────────────────────────────────── */
#define DRM_DISPLAY_MODE_LEN       32
#define DRM_MODE_TYPE_PREFERRED    (1 << 3)
#define DRM_MODE_TYPE_DRIVER       (1 << 6)
#define DRM_MODE_FLAG_PHSYNC       (1 << 0)
#define DRM_MODE_FLAG_NVSYNC       (1 << 3)
#define DRM_MODE_CONNECTOR_VIRTUAL 15
#define DRM_MODE_ENCODER_VIRTUAL   5
#define DRM_MODE_CONNECTED         1
#define DRM_MODE_SUBPIXEL_UNKNOWN  1
#define DRM_MODE_PAGE_FLIP_EVENT   0x01
#define DRM_MODE_PAGE_FLIP_ASYNC   0x02
#define DRM_MODE_PAGE_FLIP_FLAGS   (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC)
#define DRM_MODE_FB_DIRTY_ANNOTATE_COPY 0x01
#define DRM_MODE_FB_DIRTY_ANNOTATE_FILL 0x02
#define DRM_MODE_FB_DIRTY_FLAGS    (DRM_MODE_FB_DIRTY_ANNOTATE_COPY | DRM_MODE_FB_DIRTY_ANNOTATE_FILL)
#define DRM_MODE_FB_DIRTY_MAX_CLIPS 256

struct drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char     name[DRM_DISPLAY_MODE_LEN];
};

struct drm_mode_card_res {
    uint64_t fb_id_ptr;
    uint64_t crtc_id_ptr;
    uint64_t connector_id_ptr;
    uint64_t encoder_id_ptr;
    uint32_t count_fbs;
    uint32_t count_crtcs;
    uint32_t count_connectors;
    uint32_t count_encoders;
    uint32_t min_width;
    uint32_t max_width;
    uint32_t min_height;
    uint32_t max_height;
};

struct drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t x;
    uint32_t y;
    uint32_t gamma_size;
    uint32_t mode_valid;
    struct drm_mode_modeinfo mode;
};

struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

struct drm_mode_get_connector {
    uint64_t encoders_ptr;
    uint64_t modes_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_modes;
    uint32_t count_props;
    uint32_t count_encoders;
    uint32_t encoder_id;
    uint32_t connector_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    uint32_t connection;
    uint32_t mm_width;
    uint32_t mm_height;
    uint32_t subpixel;
    uint32_t pad;
};

struct drm_mode_fb_cmd {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t depth;
    uint32_t handle;
};

struct drm_mode_fb_cmd2 {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t flags;
    uint32_t handles[4];
    uint32_t pitches[4];
    uint32_t offsets[4];
    uint64_t modifier[4];
};

struct drm_mode_crtc_page_flip {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t reserved;
    uint64_t user_data;
};

struct drm_clip_rect { uint16_t x1, y1, x2, y2; };

struct drm_mode_fb_dirty_cmd {
    uint32_t fb_id;
    uint32_t flags;
    uint32_t color;
    uint32_t num_clips;
    uint64_t clips_ptr;
};

struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

struct drm_mode_map_dumb { uint32_t handle; uint32_t pad; uint64_t offset; };
struct drm_mode_destroy_dumb { uint32_t handle; };

/* drm_fourcc.h */
#define DRM_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_FORMAT_XRGB8888 DRM_FOURCC('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888 DRM_FOURCC('A', 'R', '2', '4')

/* ── virtgpu_drm.h ──────────────────────────────────────────────────────── */
#define VIRTGPU_EXECBUF_FENCE_FD_IN   0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT  0x02
#define VIRTGPU_EXECBUF_RING_IDX      0x04
#define VIRTGPU_EXECBUF_FLAGS         (VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT | VIRTGPU_EXECBUF_RING_IDX)

#define VIRTGPU_PARAM_3D_FEATURES          1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX     2
#define VIRTGPU_PARAM_RESOURCE_BLOB        3
#define VIRTGPU_PARAM_HOST_VISIBLE         4
#define VIRTGPU_PARAM_CROSS_DEVICE         5
#define VIRTGPU_PARAM_CONTEXT_INIT         6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID       0x0001
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS       0x0002
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK 0x0003
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME      0x0004

struct drm_virtgpu_map { uint64_t offset; uint32_t handle; uint32_t pad; };

struct drm_virtgpu_execbuffer {
    uint32_t flags;
    uint32_t size;
    uint64_t command;
    uint64_t bo_handles;
    uint32_t num_bo_handles;
    int32_t  fence_fd;
    uint32_t ring_idx;
    uint32_t syncobj_stride;
    uint32_t num_in_syncobjs;
    uint32_t num_out_syncobjs;
    uint64_t in_syncobjs;
    uint64_t out_syncobjs;
};

struct drm_virtgpu_getparam { uint64_t param; uint64_t value; };

struct drm_virtgpu_resource_create {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t stride;
};

struct drm_virtgpu_resource_info { uint32_t bo_handle; uint32_t res_handle; uint32_t size; uint32_t blob_mem; };

struct drm_virtgpu_3d_box { uint32_t x, y, z, w, h, d; };

struct drm_virtgpu_3d_transfer_to_host {
    uint32_t bo_handle;
    struct drm_virtgpu_3d_box box;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
};

struct drm_virtgpu_3d_transfer_from_host {
    uint32_t bo_handle;
    struct drm_virtgpu_3d_box box;
    uint32_t level;
    uint32_t offset;
    uint32_t stride;
    uint32_t layer_stride;
};

struct drm_virtgpu_3d_wait { uint32_t handle; uint32_t flags; };

struct drm_virtgpu_get_caps { uint32_t cap_set_id; uint32_t cap_set_ver; uint64_t addr; uint32_t size; uint32_t pad; };

#define VIRTGPU_BLOB_MEM_GUEST             0x0001
#define VIRTGPU_BLOB_MEM_HOST3D            0x0002
#define VIRTGPU_BLOB_MEM_HOST3D_GUEST      0x0003
#define VIRTGPU_BLOB_FLAG_USE_MAPPABLE     0x0001
#define VIRTGPU_BLOB_FLAG_USE_SHAREABLE    0x0002
struct drm_virtgpu_resource_create_blob {
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint64_t size;
    uint32_t pad;
    uint32_t cmd_size;
    uint64_t cmd;
    uint64_t blob_id;
};

struct drm_virtgpu_context_set_param { uint64_t param; uint64_t value; };
struct drm_virtgpu_context_init { uint32_t num_params; uint32_t pad; uint64_t ctx_set_params; };

/* ioctl numbers */
#define DRM_IOCTL_VERSION              DRM_IOWR(0x00, struct drm_version)
#define DRM_IOCTL_GET_MAGIC            DRM_IOR(0x02, struct drm_auth)
#define DRM_IOCTL_GEM_CLOSE            DRM_IOW(0x09, struct drm_gem_close)
#define DRM_IOCTL_GET_CAP              DRM_IOWR(0x0c, struct drm_get_cap)
#define DRM_IOCTL_SET_CLIENT_CAP       DRM_IOW(0x0d, struct drm_set_client_cap)
#define DRM_IOCTL_AUTH_MAGIC           DRM_IOW(0x11, struct drm_auth)
#define DRM_IOCTL_SET_MASTER           DRM_IO(0x1e)
#define DRM_IOCTL_DROP_MASTER          DRM_IO(0x1f)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD   DRM_IOWR(0x2d, struct drm_prime_handle)
#define DRM_IOCTL_PRIME_FD_TO_HANDLE   DRM_IOWR(0x2e, struct drm_prime_handle)

/* Single-output KMS. Field order follows Linux drm_mode.h, including src_h before src_w. */
#define DRM_MODE_OBJECT_CRTC      0xccccccccU
#define DRM_MODE_OBJECT_CONNECTOR 0xc0c0c0c0U
#define DRM_MODE_OBJECT_PLANE     0xeeeeeeeeU
#define DRM_MODE_PROP_RANGE       (1U << 1)
#define DRM_MODE_PROP_IMMUTABLE   (1U << 2)
#define DRM_MODE_PROP_ENUM        (1U << 3)
#define DRM_MODE_PROP_BLOB        (1U << 4)
#define DRM_MODE_PROP_OBJECT      (1U << 6)
#define DRM_MODE_PROP_SIGNED_RANGE (2U << 6)
#define DRM_MODE_PROP_ATOMIC      (1U << 31)
#define DRM_MODE_ATOMIC_TEST_ONLY 0x0100U
#define DRM_MODE_ATOMIC_NONBLOCK  0x0200U
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400U
struct drm_mode_get_plane_res { uint64_t plane_id_ptr; uint32_t count_planes; };
struct drm_mode_get_plane {
    uint32_t plane_id, crtc_id, fb_id, possible_crtcs, gamma_size, count_format_types;
    uint64_t format_type_ptr;
};
struct drm_mode_set_plane {
    uint32_t plane_id, crtc_id, fb_id, flags;
    int32_t crtc_x, crtc_y;
    uint32_t crtc_w, crtc_h, src_x, src_y, src_h, src_w;
};
struct drm_mode_obj_get_properties {
    uint64_t props_ptr, prop_values_ptr;
    uint32_t count_props, obj_id, obj_type;
};
struct drm_mode_get_property {
    uint64_t values_ptr, enum_blob_ptr;
    uint32_t prop_id, flags;
    char name[32];
    uint32_t count_values, count_enum_blobs;
};
struct drm_mode_property_enum { uint64_t value; char name[32]; };
struct drm_mode_get_blob { uint32_t blob_id, length; uint64_t data; };
struct drm_mode_create_blob { uint64_t data; uint32_t length, blob_id; };
struct drm_mode_destroy_blob { uint32_t blob_id; };
struct drm_mode_atomic {
    uint32_t flags, count_objs;
    uint64_t objs_ptr, count_props_ptr, props_ptr, prop_values_ptr, reserved, user_data;
};

#define DRM_IOCTL_MODE_GETPROPERTY       DRM_IOWR(0xAA, struct drm_mode_get_property)
#define DRM_IOCTL_MODE_GETPROPBLOB       DRM_IOWR(0xAC, struct drm_mode_get_blob)
#define DRM_IOCTL_MODE_GETFB             DRM_IOWR(0xAD, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_GETPLANERESOURCES DRM_IOWR(0xB5, struct drm_mode_get_plane_res)
#define DRM_IOCTL_MODE_GETPLANE          DRM_IOWR(0xB6, struct drm_mode_get_plane)
#define DRM_IOCTL_MODE_SETPLANE          DRM_IOWR(0xB7, struct drm_mode_set_plane)
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES DRM_IOWR(0xB9, struct drm_mode_obj_get_properties)
#define DRM_IOCTL_MODE_ATOMIC            DRM_IOWR(0xBC, struct drm_mode_atomic)
#define DRM_IOCTL_MODE_CREATEPROPBLOB    DRM_IOWR(0xBD, struct drm_mode_create_blob)
#define DRM_IOCTL_MODE_DESTROYPROPBLOB   DRM_IOWR(0xBE, struct drm_mode_destroy_blob)
#define DRM_IOCTL_MODE_GETFB2            DRM_IOWR(0xCE, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_GETRESOURCES    DRM_IOWR(0xA0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_CREATE_LEASE    DRM_IOWR(0xC6, struct drm_mode_create_lease)
#define DRM_IOCTL_MODE_LIST_LESSEES    DRM_IOWR(0xC7, struct drm_mode_list_lessees)
#define DRM_IOCTL_MODE_GET_LEASE       DRM_IOWR(0xC8, struct drm_mode_get_lease)
#define DRM_IOCTL_MODE_REVOKE_LEASE    DRM_IOWR(0xC9, struct drm_mode_revoke_lease)
#define DRM_IOCTL_MODE_GETCRTC         DRM_IOWR(0xA1, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_SETCRTC         DRM_IOWR(0xA2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_GETENCODER      DRM_IOWR(0xA6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR    DRM_IOWR(0xA7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_ADDFB           DRM_IOWR(0xAE, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_RMFB            DRM_IOWR(0xAF, uint32_t)
#define DRM_IOCTL_MODE_PAGE_FLIP       DRM_IOWR(0xB0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_DIRTYFB         DRM_IOWR(0xB1, struct drm_mode_fb_dirty_cmd)
#define DRM_IOCTL_MODE_CREATE_DUMB     DRM_IOWR(0xB2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB        DRM_IOWR(0xB3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB    DRM_IOWR(0xB4, struct drm_mode_destroy_dumb)
#define DRM_IOCTL_MODE_ADDFB2          DRM_IOWR(0xB8, struct drm_mode_fb_cmd2)

#define DRM_IOCTL_VIRTGPU_MAP                DRM_IOWR(DRM_COMMAND_BASE + 0x01, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER         DRM_IOWR(DRM_COMMAND_BASE + 0x02, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_GETPARAM           DRM_IOWR(DRM_COMMAND_BASE + 0x03, struct drm_virtgpu_getparam)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE    DRM_IOWR(DRM_COMMAND_BASE + 0x04, struct drm_virtgpu_resource_create)
#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO      DRM_IOWR(DRM_COMMAND_BASE + 0x05, struct drm_virtgpu_resource_info)
#define DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST DRM_IOWR(DRM_COMMAND_BASE + 0x06, struct drm_virtgpu_3d_transfer_from_host)
#define DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST   DRM_IOWR(DRM_COMMAND_BASE + 0x07, struct drm_virtgpu_3d_transfer_to_host)
#define DRM_IOCTL_VIRTGPU_WAIT               DRM_IOWR(DRM_COMMAND_BASE + 0x08, struct drm_virtgpu_3d_wait)
#define DRM_IOCTL_VIRTGPU_GET_CAPS           DRM_IOWR(DRM_COMMAND_BASE + 0x09, struct drm_virtgpu_get_caps)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB DRM_IOWR(DRM_COMMAND_BASE + 0x0a, struct drm_virtgpu_resource_create_blob)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT       DRM_IOWR(DRM_COMMAND_BASE + 0x0b, struct drm_virtgpu_context_init)

/* ── sync_file.h (fence file descriptors returned by EXECBUFFER) ────────── */
#define SYNC_IOCTL_MAGIC  '>'
#define SYNC_FENCE_NAME_SIZE 32
struct sync_merge_data { char name[SYNC_FENCE_NAME_SIZE]; int32_t fd2; int32_t fence; uint32_t flags; uint32_t pad; };
#define SYNC_IOC_MERGE \
    (((DRM_IOCTL_DIRECTION_WRITE | DRM_IOCTL_DIRECTION_READ) << DRM_IOCTL_DIRECTION_SHIFT) | \
     ((uint32_t)sizeof(struct sync_merge_data) << DRM_IOCTL_SIZE_SHIFT) | ((uint32_t)SYNC_IOCTL_MAGIC << DRM_IOCTL_TYPE_SHIFT) | 3U)
