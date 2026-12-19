/* kernel/drivers/audio/alsa/alsa_uapi.h — Linux ALSA ioctl ABI (include/uapi/sound/asound.h, x86_64), shared by the kernel and alsa_test (see docs/drivers/audio.md). */
#pragma once
#include <stdint.h>

#define ALSA_IOCTL(direction, type, number, size) \
    (((uint32_t)(direction) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)(type) << 8) | (uint32_t)(number))
#define ALSA_IOCTL_NONE  0
#define ALSA_IOCTL_WRITE 1
#define ALSA_IOCTL_READ  2
#define ALSA_IOCTL_READ_WRITE 3

struct alsa_timespec { int64_t tv_sec; int64_t tv_nsec; };

/* ── PCM ──────────────────────────────────────────────────────────────── */

#define SNDRV_PCM_VERSION  ((2 << 16) | (0 << 8) | 15)

#define SNDRV_PCM_STREAM_PLAYBACK 0
#define SNDRV_PCM_STREAM_CAPTURE  1

#define SNDRV_PCM_STATE_OPEN         0
#define SNDRV_PCM_STATE_SETUP        1
#define SNDRV_PCM_STATE_PREPARED     2
#define SNDRV_PCM_STATE_RUNNING      3
#define SNDRV_PCM_STATE_XRUN         4
#define SNDRV_PCM_STATE_DRAINING     5
#define SNDRV_PCM_STATE_PAUSED       6
#define SNDRV_PCM_STATE_DISCONNECTED 8

#define SNDRV_PCM_ACCESS_MMAP_INTERLEAVED 0
#define SNDRV_PCM_ACCESS_RW_INTERLEAVED   3
#define SNDRV_PCM_FORMAT_S16_LE           2
#define SNDRV_PCM_FORMAT_S32_LE           10
#define SNDRV_PCM_FORMAT_S24_3LE          32
#define SNDRV_PCM_SUBFORMAT_STD           0

#define SNDRV_PCM_HW_PARAM_ACCESS       0
#define SNDRV_PCM_HW_PARAM_FORMAT       1
#define SNDRV_PCM_HW_PARAM_SUBFORMAT    2
#define SNDRV_PCM_HW_PARAM_FIRST_MASK   SNDRV_PCM_HW_PARAM_ACCESS
#define SNDRV_PCM_HW_PARAM_LAST_MASK    SNDRV_PCM_HW_PARAM_SUBFORMAT
#define SNDRV_PCM_HW_PARAM_SAMPLE_BITS  8
#define SNDRV_PCM_HW_PARAM_FRAME_BITS   9
#define SNDRV_PCM_HW_PARAM_CHANNELS     10
#define SNDRV_PCM_HW_PARAM_RATE         11
#define SNDRV_PCM_HW_PARAM_PERIOD_TIME  12
#define SNDRV_PCM_HW_PARAM_PERIOD_SIZE  13
#define SNDRV_PCM_HW_PARAM_PERIOD_BYTES 14
#define SNDRV_PCM_HW_PARAM_PERIODS      15
#define SNDRV_PCM_HW_PARAM_BUFFER_TIME  16
#define SNDRV_PCM_HW_PARAM_BUFFER_SIZE  17
#define SNDRV_PCM_HW_PARAM_BUFFER_BYTES 18
#define SNDRV_PCM_HW_PARAM_TICK_TIME    19
#define SNDRV_PCM_HW_PARAM_FIRST_INTERVAL SNDRV_PCM_HW_PARAM_SAMPLE_BITS
#define SNDRV_PCM_HW_PARAM_LAST_INTERVAL  SNDRV_PCM_HW_PARAM_TICK_TIME

/* struct snd_interval bit fields */
#define SNDRV_INTERVAL_OPEN_MINIMUM 0x1
#define SNDRV_INTERVAL_OPEN_MAXIMUM 0x2
#define SNDRV_INTERVAL_INTEGER      0x4
#define SNDRV_INTERVAL_EMPTY        0x8

#define SNDRV_PCM_INFO_MMAP           0x00000001
#define SNDRV_PCM_INFO_MMAP_VALID     0x00000002
#define SNDRV_PCM_INFO_SYNC_APPLPTR   0x00000020
#define SNDRV_PCM_INFO_INTERLEAVED    0x00000100
#define SNDRV_PCM_INFO_BLOCK_TRANSFER 0x00010000
#define SNDRV_PCM_INFO_PAUSE          0x00080000

#define SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY  0
#define SNDRV_PCM_TSTAMP_TYPE_MONOTONIC     1
#define SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW 2

#define SNDRV_PCM_SYNC_PTR_HWSYNC    (1 << 0)
#define SNDRV_PCM_SYNC_PTR_APPL      (1 << 1)
#define SNDRV_PCM_SYNC_PTR_AVAIL_MIN (1 << 2)

#define SNDRV_PCM_MMAP_OFFSET_DATA        0x00000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS_OLD  0x80000000
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD 0x81000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS_NEW  0x82000000
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW 0x83000000

struct snd_interval { uint32_t min; uint32_t max; uint32_t flags; };
struct snd_mask { uint32_t bits[8]; };

struct snd_pcm_hw_params {
    uint32_t flags;
    struct snd_mask masks[SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK + 1];
    struct snd_mask mres[5];
    struct snd_interval intervals[SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1];
    struct snd_interval ires[9];
    uint32_t rmask;
    uint32_t cmask;
    uint32_t info;
    uint32_t msbits;
    uint32_t rate_num;
    uint32_t rate_den;
    uint64_t fifo_size;
    uint8_t  sync[16];
    uint8_t  reserved[48];
};

struct snd_pcm_sw_params {
    int32_t  tstamp_mode;
    uint32_t period_step;
    uint32_t sleep_min;
    uint64_t avail_min;
    uint64_t xfer_align;
    uint64_t start_threshold;
    uint64_t stop_threshold;
    uint64_t silence_threshold;
    uint64_t silence_size;
    uint64_t boundary;
    uint32_t proto;
    uint32_t tstamp_type;
    uint8_t  reserved[56];
};

struct snd_pcm_info {
    uint32_t device;
    uint32_t subdevice;
    int32_t  stream;
    int32_t  card;
    uint8_t  id[64];
    uint8_t  name[80];
    uint8_t  subname[32];
    int32_t  dev_class;
    int32_t  dev_subclass;
    uint32_t subdevices_count;
    uint32_t subdevices_avail;
    uint8_t  sync[16];
    uint8_t  reserved[64];
};

struct snd_pcm_status {
    int32_t  state;
    struct alsa_timespec trigger_tstamp;
    struct alsa_timespec tstamp;
    uint64_t appl_ptr;
    uint64_t hw_ptr;
    int64_t  delay;
    uint64_t avail;
    uint64_t avail_max;
    uint64_t overrange;
    int32_t  suspended_state;
    uint32_t audio_tstamp_data;
    struct alsa_timespec audio_tstamp;
    struct alsa_timespec driver_tstamp;
    uint32_t audio_tstamp_accuracy;
    uint8_t  reserved[20];
};

struct snd_pcm_mmap_status {
    int32_t  state;
    int32_t  pad1;
    uint64_t hw_ptr;
    struct alsa_timespec tstamp;
    int32_t  suspended_state;
    struct alsa_timespec audio_tstamp;
};

struct snd_pcm_mmap_control {
    uint64_t appl_ptr;
    uint64_t avail_min;
};

struct snd_pcm_sync_ptr {
    uint32_t flags;
    uint32_t pad1;
    union { struct snd_pcm_mmap_status status; uint8_t reserved[64]; } s;
    union { struct snd_pcm_mmap_control control; uint8_t reserved[64]; } c;
};

struct snd_xferi {
    int64_t  result;
    uint64_t buf;
    uint64_t frames;
};

struct snd_pcm_channel_info {
    uint32_t channel;
    uint32_t pad;
    int64_t  offset;
    uint32_t first;
    uint32_t step;
};

#define SNDRV_PCM_IOCTL_PVERSION      ALSA_IOCTL(ALSA_IOCTL_READ, 'A', 0x00, sizeof(int32_t))
#define SNDRV_PCM_IOCTL_INFO          ALSA_IOCTL(ALSA_IOCTL_READ, 'A', 0x01, sizeof(struct snd_pcm_info))
#define SNDRV_PCM_IOCTL_TSTAMP        ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x02, sizeof(int32_t))
#define SNDRV_PCM_IOCTL_TTSTAMP       ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x03, sizeof(int32_t))
#define SNDRV_PCM_IOCTL_USER_PVERSION ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x04, sizeof(int32_t))
#define SNDRV_PCM_IOCTL_HW_REFINE     ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'A', 0x10, sizeof(struct snd_pcm_hw_params))
#define SNDRV_PCM_IOCTL_HW_PARAMS     ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'A', 0x11, sizeof(struct snd_pcm_hw_params))
#define SNDRV_PCM_IOCTL_HW_FREE       ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x12, 0)
#define SNDRV_PCM_IOCTL_SW_PARAMS     ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'A', 0x13, sizeof(struct snd_pcm_sw_params))
#define SNDRV_PCM_IOCTL_STATUS        ALSA_IOCTL(ALSA_IOCTL_READ, 'A', 0x20, sizeof(struct snd_pcm_status))
#define SNDRV_PCM_IOCTL_DELAY         ALSA_IOCTL(ALSA_IOCTL_READ, 'A', 0x21, sizeof(int64_t))
#define SNDRV_PCM_IOCTL_HWSYNC        ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x22, 0)
#define SNDRV_PCM_IOCTL_SYNC_PTR      ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'A', 0x23, sizeof(struct snd_pcm_sync_ptr))
#define SNDRV_PCM_IOCTL_STATUS_EXT    ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'A', 0x24, sizeof(struct snd_pcm_status))
#define SNDRV_PCM_IOCTL_CHANNEL_INFO  ALSA_IOCTL(ALSA_IOCTL_READ, 'A', 0x32, sizeof(struct snd_pcm_channel_info))
#define SNDRV_PCM_IOCTL_PREPARE       ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x40, 0)
#define SNDRV_PCM_IOCTL_RESET         ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x41, 0)
#define SNDRV_PCM_IOCTL_START         ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x42, 0)
#define SNDRV_PCM_IOCTL_DROP          ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x43, 0)
#define SNDRV_PCM_IOCTL_DRAIN         ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x44, 0)
#define SNDRV_PCM_IOCTL_PAUSE         ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x45, sizeof(int32_t))
#define SNDRV_PCM_IOCTL_REWIND        ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x46, sizeof(uint64_t))
#define SNDRV_PCM_IOCTL_RESUME        ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x47, 0)
#define SNDRV_PCM_IOCTL_XRUN          ALSA_IOCTL(ALSA_IOCTL_NONE, 'A', 0x48, 0)
#define SNDRV_PCM_IOCTL_FORWARD       ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x49, sizeof(uint64_t))
#define SNDRV_PCM_IOCTL_WRITEI_FRAMES ALSA_IOCTL(ALSA_IOCTL_WRITE, 'A', 0x50, sizeof(struct snd_xferi))
#define SNDRV_PCM_IOCTL_READI_FRAMES  ALSA_IOCTL(ALSA_IOCTL_READ, 'A', 0x51, sizeof(struct snd_xferi))

/* ── Control ──────────────────────────────────────────────────────────── */

#define SNDRV_CTL_VERSION ((2 << 16) | (0 << 8) | 9)

#define SNDRV_CTL_ELEM_TYPE_BOOLEAN 1
#define SNDRV_CTL_ELEM_TYPE_INTEGER 2
#define SNDRV_CTL_ELEM_IFACE_CARD   0
#define SNDRV_CTL_ELEM_IFACE_MIXER  2
#define SNDRV_CTL_ELEM_ACCESS_READ     (1 << 0)
#define SNDRV_CTL_ELEM_ACCESS_WRITE    (1 << 1)
#define SNDRV_CTL_ELEM_ACCESS_TLV_READ (1 << 4)
#define SNDRV_CTL_TLVT_DB_SCALE     1
#define SNDRV_CTL_POWER_D0          0x0000

struct snd_ctl_card_info {
    int32_t card;
    int32_t pad;
    uint8_t id[16];
    uint8_t driver[16];
    uint8_t name[32];
    uint8_t longname[80];
    uint8_t reserved_[16];
    uint8_t mixername[80];
    uint8_t components[128];
};

struct snd_ctl_elem_id {
    uint32_t numid;
    int32_t  iface;
    uint32_t device;
    uint32_t subdevice;
    uint8_t  name[44];
    uint32_t index;
};

struct snd_ctl_elem_list {
    uint32_t offset;
    uint32_t space;
    uint32_t used;
    uint32_t count;
    uint64_t pids;
    uint8_t  reserved[50];
};

struct snd_ctl_elem_info {
    struct snd_ctl_elem_id id;
    int32_t  type;
    uint32_t access;
    uint32_t count;
    int32_t  owner;
    union {
        struct { int64_t min; int64_t max; int64_t step; } integer;
        uint8_t reserved[128];
    } value;
    uint8_t reserved[64];
};

struct snd_ctl_elem_value {
    struct snd_ctl_elem_id id;
    uint32_t indirect;
    union {
        int64_t integer[128];
        uint8_t reserved[1024];
    } value;
    uint8_t reserved[128];
};

struct snd_ctl_tlv {
    uint32_t numid;
    uint32_t length;    /* bytes of tlv[] */
    uint32_t tlv[];
};

#define SNDRV_CTL_IOCTL_PVERSION             ALSA_IOCTL(ALSA_IOCTL_READ, 'U', 0x00, sizeof(int32_t))
#define SNDRV_CTL_IOCTL_CARD_INFO            ALSA_IOCTL(ALSA_IOCTL_READ, 'U', 0x01, sizeof(struct snd_ctl_card_info))
#define SNDRV_CTL_IOCTL_ELEM_LIST            ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x10, sizeof(struct snd_ctl_elem_list))
#define SNDRV_CTL_IOCTL_ELEM_INFO            ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x11, sizeof(struct snd_ctl_elem_info))
#define SNDRV_CTL_IOCTL_ELEM_READ            ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x12, sizeof(struct snd_ctl_elem_value))
#define SNDRV_CTL_IOCTL_ELEM_WRITE           ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x13, sizeof(struct snd_ctl_elem_value))
#define SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS     ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x16, sizeof(int32_t))
#define SNDRV_CTL_IOCTL_TLV_READ             ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x1A, sizeof(struct snd_ctl_tlv))
#define SNDRV_CTL_IOCTL_HWDEP_NEXT_DEVICE    ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x20, sizeof(int32_t))
#define SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE      ALSA_IOCTL(ALSA_IOCTL_READ, 'U', 0x30, sizeof(int32_t))
#define SNDRV_CTL_IOCTL_PCM_INFO             ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x31, sizeof(struct snd_pcm_info))
#define SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE ALSA_IOCTL(ALSA_IOCTL_WRITE, 'U', 0x32, sizeof(int32_t))
#define SNDRV_CTL_IOCTL_RAWMIDI_NEXT_DEVICE  ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'U', 0x40, sizeof(int32_t))
#define SNDRV_CTL_IOCTL_POWER_STATE          ALSA_IOCTL(ALSA_IOCTL_READ, 'U', 0xD1, sizeof(int32_t))

/* ── Timer ────────────────────────────────────────────────────────────── */

#define SNDRV_TIMER_VERSION ((2 << 16) | (0 << 8) | 8)

#define SNDRV_TIMER_CLASS_NONE   (-1)
#define SNDRV_TIMER_CLASS_GLOBAL 1
#define SNDRV_TIMER_CLASS_PCM    3
#define SNDRV_TIMER_SCLASS_NONE  0
#define SNDRV_TIMER_GLOBAL_SYSTEM 0
#define SNDRV_TIMER_FLG_AUTO     (1 << 0)
#define SNDRV_TIMER_EVENT_RESOLUTION 0
#define SNDRV_TIMER_EVENT_TICK   1
#define SNDRV_TIMER_EVENT_START  2
#define SNDRV_TIMER_EVENT_STOP   3
#define SNDRV_TIMER_EVENT_CONTINUE 4
#define SNDRV_TIMER_EVENT_PAUSE  5

struct snd_timer_id {
    int32_t dev_class;
    int32_t dev_sclass;
    int32_t card;
    int32_t device;
    int32_t subdevice;
};

struct snd_timer_select {
    struct snd_timer_id id;
    uint8_t reserved[32];
};

struct snd_timer_info {
    uint32_t flags;
    int32_t  card;
    uint8_t  id[64];
    uint8_t  name[80];
    uint64_t reserved0;
    uint64_t resolution;
    uint8_t  reserved[64];
};

struct snd_timer_params {
    uint32_t flags;
    uint32_t ticks;
    uint32_t queue_size;
    uint32_t reserved0;
    uint32_t filter;
    uint8_t  reserved[60];
};

struct snd_timer_status {
    struct alsa_timespec tstamp;
    uint32_t resolution;
    uint32_t lost;
    uint32_t overrun;
    uint32_t queue;
    uint8_t  reserved[64];
};

struct snd_timer_read { uint32_t resolution; uint32_t ticks; };

struct snd_timer_tread {
    int32_t  event;
    struct alsa_timespec tstamp;
    uint32_t val;
};

#define SNDRV_TIMER_IOCTL_PVERSION    ALSA_IOCTL(ALSA_IOCTL_READ, 'T', 0x00, sizeof(int32_t))
#define SNDRV_TIMER_IOCTL_NEXT_DEVICE ALSA_IOCTL(ALSA_IOCTL_READ_WRITE, 'T', 0x01, sizeof(struct snd_timer_id))
#define SNDRV_TIMER_IOCTL_TREAD_OLD   ALSA_IOCTL(ALSA_IOCTL_WRITE, 'T', 0x02, sizeof(int32_t))
#define SNDRV_TIMER_IOCTL_TREAD64     ALSA_IOCTL(ALSA_IOCTL_WRITE, 'T', 0xA4, sizeof(int32_t))
#define SNDRV_TIMER_IOCTL_SELECT      ALSA_IOCTL(ALSA_IOCTL_WRITE, 'T', 0x10, sizeof(struct snd_timer_select))
#define SNDRV_TIMER_IOCTL_INFO        ALSA_IOCTL(ALSA_IOCTL_READ, 'T', 0x11, sizeof(struct snd_timer_info))
#define SNDRV_TIMER_IOCTL_PARAMS      ALSA_IOCTL(ALSA_IOCTL_WRITE, 'T', 0x12, sizeof(struct snd_timer_params))
#define SNDRV_TIMER_IOCTL_STATUS      ALSA_IOCTL(ALSA_IOCTL_READ, 'T', 0x14, sizeof(struct snd_timer_status))
#define SNDRV_TIMER_IOCTL_START       ALSA_IOCTL(ALSA_IOCTL_NONE, 'T', 0xA0, 0)
#define SNDRV_TIMER_IOCTL_STOP        ALSA_IOCTL(ALSA_IOCTL_NONE, 'T', 0xA1, 0)
#define SNDRV_TIMER_IOCTL_CONTINUE    ALSA_IOCTL(ALSA_IOCTL_NONE, 'T', 0xA2, 0)
#define SNDRV_TIMER_IOCTL_PAUSE       ALSA_IOCTL(ALSA_IOCTL_NONE, 'T', 0xA3, 0)

/* Layout checks against the Linux x86_64 sizes encoded in the ioctl numbers. */
_Static_assert(sizeof(struct snd_pcm_hw_params) == 608, "snd_pcm_hw_params");
_Static_assert(sizeof(struct snd_pcm_sw_params) == 136, "snd_pcm_sw_params");
_Static_assert(sizeof(struct snd_pcm_info) == 288, "snd_pcm_info");
_Static_assert(sizeof(struct snd_pcm_status) == 152, "snd_pcm_status");
_Static_assert(sizeof(struct snd_pcm_mmap_status) == 56, "snd_pcm_mmap_status");
_Static_assert(sizeof(struct snd_pcm_sync_ptr) == 136, "snd_pcm_sync_ptr");
_Static_assert(sizeof(struct snd_pcm_channel_info) == 24, "snd_pcm_channel_info");
_Static_assert(sizeof(struct snd_ctl_card_info) == 376, "snd_ctl_card_info");
_Static_assert(sizeof(struct snd_ctl_elem_list) == 80, "snd_ctl_elem_list");
_Static_assert(sizeof(struct snd_ctl_elem_info) == 272, "snd_ctl_elem_info");
_Static_assert(sizeof(struct snd_ctl_elem_value) == 1224, "snd_ctl_elem_value");
_Static_assert(sizeof(struct snd_timer_select) == 52, "snd_timer_select");
_Static_assert(sizeof(struct snd_timer_info) == 232, "snd_timer_info");
_Static_assert(sizeof(struct snd_timer_params) == 80, "snd_timer_params");
_Static_assert(sizeof(struct snd_timer_status) == 96, "snd_timer_status");
_Static_assert(sizeof(struct snd_timer_tread) == 32, "snd_timer_tread");
