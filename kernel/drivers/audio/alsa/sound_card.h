/* kernel/drivers/audio/alsa/sound_card.h — sound card registry behind /dev/snd: drivers (HDA, virtio-snd, USB audio) plug in here (see docs/drivers/audio.md). */
#pragma once
#include <stdint.h>
#include "mm/physical/dma.h"
#include "mm/virtual/user_memory.h"
#include "lib/locks/sleep_lock.h"
#include "device/device.h"
#include "compatibility/linux/process/wait.h"

#define SOUND_CARD_MAXIMUM          8
#define SOUND_CONTROL_MAXIMUM       16
#define SOUND_DIRECTION_PLAYBACK    0
#define SOUND_DIRECTION_CAPTURE     1
#define SOUND_DIRECTION_COUNT       2
/* Linux SNDRV_PCM_RATE_* bits: bit n is sound_rate_values[n]. */
#define SOUND_RATE_COUNT            13
#define SOUND_RATE_44100            (1u << 6)
#define SOUND_RATE_48000            (1u << 7)
#define SOUND_CHANNELS              2
#define SOUND_FRAME_BYTES           4          /* S16_LE stereo, the format HDA and virtio-snd program */
#define SOUND_FORMAT_BIT(format)    (1ull << (format))   /* SNDRV_PCM_FORMAT_* below 64 */
#define SOUND_BUFFER_BYTES_MAXIMUM  (128u * 1024u)
#define SOUND_PERIODS_MAXIMUM       32

typedef struct sound_card sound_card_t;

extern const uint32_t sound_rate_values[SOUND_RATE_COUNT];

/* What one direction of a card can do; hw_params offers the union, stream_supported rejects combinations it lacks. */
typedef struct {
    uint32_t rates;             /* SOUND_RATE_* */
    uint64_t formats;           /* SOUND_FORMAT_BIT(SNDRV_PCM_FORMAT_*) */
    uint8_t  channels_minimum;
    uint8_t  channels_maximum;
} sound_stream_capabilities_t;

/* Stream geometry handed to the driver at hw_params (to check) and prepare time. */
typedef struct {
    uint32_t rate;
    uint32_t format;            /* SNDRV_PCM_FORMAT_* */
    uint32_t channels;
    uint32_t frame_bytes;
    uint8_t *buffer;            /* the ring, for drivers that copy instead of letting the device read it */
    uint64_t buffer_physical;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
} sound_stream_setup_t;

/* Mixer element: an INTEGER volume (with a dB scale) or a BOOLEAN switch for one direction, or a read-only jack state. */
typedef struct {
    char    name[44];
    int     is_switch;
    int     is_jack;            /* read-only BOOLEAN in the CARD interface, like Linux "Headphone Jack" */
    int     direction;
    int32_t maximum;
    int32_t value;
    int32_t decibel_minimum;    /* 0.01 dB at value 0, for the TLV dB scale */
    int32_t decibel_step;       /* 0.01 dB per step */
    uint32_t private_value;     /* the driver's own number for the element */
} sound_control_t;

typedef struct {
    int      (*stream_prepare)(sound_card_t *card, int direction, const sound_stream_setup_t *setup);
    void     (*stream_start)(sound_card_t *card, int direction);
    void     (*stream_stop)(sound_card_t *card, int direction);
    /* Bytes the hardware has consumed or filled in the current buffer cycle, 0 .. buffer_bytes - 1. */
    uint32_t (*stream_position)(sound_card_t *card, int direction);
    /* Unbinds the converter after the last use; may be NULL. */
    void     (*stream_close)(sound_card_t *card, int direction);
    /* The application pointer moved (frames since prepare); drivers that queue periods explicitly react; may be NULL. */
    void     (*stream_application_moved)(sound_card_t *card, int direction, uint64_t application_frames);
    /* Thread-context work after an interrupt (completed virtqueue buffers); may be NULL. */
    void     (*service)(sound_card_t *card);
    /* Programs a mixer element's new value; NULL for cards without controls. */
    void     (*control_apply)(sound_card_t *card, const sound_control_t *control);
    /* hw_params: 0 when the driver has no stream for this rate, format and channel count; NULL accepts every combination. */
    int      (*stream_supported)(sound_card_t *card, int direction, const sound_stream_setup_t *setup);
    /* After sound_card_disconnect, once the last open file is gone: frees the card's memory; NULL for cards that never go. */
    void     (*card_free)(sound_card_t *card);
} sound_card_operations_t;

struct sound_card {
    int         index;
    const char *driver;
    const char *name;
    const char *long_name;
    const char *mixer_name;
    const sound_card_operations_t *operations;
    void       *driver_data;
    int         has_direction[SOUND_DIRECTION_COUNT];
    sound_stream_capabilities_t capabilities[SOUND_DIRECTION_COUNT];
    int         can_pause;          /* stream_stop + stream_start resume at the same position */
    uint64_t    dma_limit;          /* highest bus address the card can DMA to (DMA_LIMIT_*) */
    int         control_count;
    sound_control_t controls[SOUND_CONTROL_MAXIMUM];
    void       *streams[SOUND_DIRECTION_COUNT];   /* PCM runtime, owned by sound_pcm.c */
    device_t   *parent;             /* the controller's device, set by the driver */
    device_t    device;             /* card<N> in /sys/class/sound */
    device_t    control_device;
    device_t    pcm_devices[SOUND_DIRECTION_COUNT];
    sleep_lock_t lock;          /* held by every ioctl, poll, open, close and service pass on this card; dropped while a PCM call waits */
    int         disconnected;       /* set under the lock: no driver operation runs afterwards, files get -ENODEV */
    linux_wait_queue_t control_queue;   /* control pollers, woken only by the unplug */
    uint32_t    references;         /* the driver's, one per /dev/snd node, and short-lived ones of the services thread */
};

/* Creates /dev/snd/controlC<n>, pcmC<n>D0p/c (and /dev/snd/timer once). Returns 0, or -1 after which card_free (if any) frees it. */
int  sound_card_register(sound_card_t *card);
/* Hot-unplug, from thread context: no driver operation runs after it returns, open files get -ENODEV and the nodes go;
   the card is freed through operations->card_free once the last open file and mapping are gone. */
void sound_card_disconnect(sound_card_t *card);
/* S16_LE stereo at 44.1 and 48 kHz, the format HDA and virtio-snd program. */
void sound_capabilities_set_stereo(sound_stream_capabilities_t *capabilities, uint32_t rates);
/* Interrupt-safe: one period completed on this direction. */
void sound_period_elapsed(sound_card_t *card, int direction);
/* Interrupt-safe: asks the kernel services thread to run sound_service. */
void sound_card_interrupt(void);
/* Kernel services thread: driver service hooks, hardware pointer updates, xrun and drain handling. */
void sound_service(void);
/* Probes HDA and virtio-snd and registers what it finds. */
void sound_initialize(void);

/* ── Between the sound core files ─────────────────────────────────────── */
void sound_bytes_copy(void *destination, const void *source, uint64_t length);
void sound_bytes_zero(void *destination, uint64_t length);
void sound_text_copy(uint8_t *destination, const char *source, uint64_t capacity);
/* The card in slot index (0..SOUND_CARD_MAXIMUM - 1) with a reference for the caller, or NULL. */
sound_card_t *sound_card_get(int index);
void sound_card_retain(sound_card_t *card);
void sound_card_put(sound_card_t *card);
/* The application pointer of a stream (frames since prepare): drivers that pad an underrun with silence read it. */
uint64_t sound_pcm_application_pointer(sound_card_t *card, int direction);
/* Linux snd_pcm_format_physical_width: bits one sample takes in memory, 0 for formats the core does not know. */
uint32_t sound_format_width(uint32_t format);
int  sound_pcm_create(sound_card_t *card, int direction, void *directory);
void sound_pcm_service(sound_card_t *card, int direction);
/* Under the card lock: the stream state becomes DISCONNECTED and its waiters wake. */
void sound_pcm_disconnect(sound_card_t *card, int direction);
void sound_pcm_free(sound_card_t *card, int direction);
int  sound_control_create(sound_card_t *card, void *directory);
/* CTL PCM_INFO: the snd_pcm_info of the card's device 0 stream named in the request. */
int64_t sound_pcm_card_info(sound_card_t *card, uint64_t argument);
int  sound_timer_create(void *directory, device_t *device);
/* Called by the PCM code once per period interrupt of a running stream. */
void sound_timer_pcm_period(sound_card_t *card, int direction, uint64_t period_nanoseconds);
/* A selected PCM timer of an unplugged card stops and reports -EBADFD, like an unselected timer. */
void sound_timer_card_removed(sound_card_t *card);

/* One /dev/snd node with its sound class device (Linux static minors: control card*32, playback +16, capture +24, timer 33). */
typedef struct {
    void        *directory;
    const char  *name;
    vnode_ops_t *operations;
    void        *private_data;
    device_t    *device;
    device_t    *parent;        /* the card device, NULL for the timer */
    uint32_t     minor;
} sound_node_t;

#define SOUND_MINORS_PER_CARD   32
#define SOUND_MINOR_PLAYBACK    16
#define SOUND_MINOR_CAPTURE     24
#define SOUND_MINOR_TIMER       33

int sound_node_create(const sound_node_t *node);
/* Unlinks /dev/snd/<name>; the node's release drops its card reference once nobody holds it open. */
void sound_node_remove(const char *name);
/* From a card node's vnode release: frees the vnode and drops its card reference once it is unlinked and unused. */
void sound_node_release(vnode_t *vnode, sound_card_t *card);
/* Every /dev/snd node's open installs these: read, poll and ioctl reach its vnode operations without the kernel lock. */
struct open_file;
void sound_file_attach(struct open_file *file);
