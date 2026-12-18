/* kernel/drivers/audio/alsa/sound_timer.c — /dev/snd/timer: the ALSA system timer and the PCM period timers (see docs/drivers/audio.md). */
#include "sound_card.h"
#include "alsa_uapi.h"
#include "hal/platform/time/system_timer.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "sched/sched.h"
#include "core/kernel_services.h"
#include "compatibility/linux/process/wait.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/cpu/spinlock.h"
#include <stddef.h>

#define TIMER_QUEUE_LENGTH       32
#define TIMER_QUEUE_MINIMUM      32       /* Linux accepts a queue_size of 0 (keep) or 32..1024 */
#define TIMER_QUEUE_MAXIMUM      1024
#define TIMER_NANOSECONDS_PER_SECOND 1000000000ull
#define TIMER_SOURCE_NONE        0
#define TIMER_SOURCE_SYSTEM      1
#define TIMER_SOURCE_PCM         2

typedef struct {
    int32_t  event;                     /* TREAD event, or the resolution of a plain snd_timer_read record */
    uint64_t nanoseconds;
    uint32_t value;
} sound_timer_event_t;

typedef struct {
    int      open;
    int      source;
    sound_card_t *card;
    int      direction;
    int      running;
    int      timestamp_read;            /* TREAD: queue snd_timer_tread records instead of snd_timer_read */
    uint32_t flags;
    uint32_t ticks;
    uint32_t filter;
    uint64_t resolution;                /* nanoseconds per tick */
    uint32_t last_resolution;
    uint64_t next_expiry;               /* system timer: monotonic nanoseconds */
    uint32_t pcm_periods;
    uint32_t lost;
    uint64_t last_event;
    sound_timer_event_t queue[TIMER_QUEUE_LENGTH];
    uint32_t queue_head;
    uint32_t queue_used;
} sound_timer_t;

/* timer_lock (interrupts off) guards every field: ioctls, the timer thread and the services thread's PCM periods. */
static sound_timer_t timer;
static spinlock_t timer_lock = SPINLOCK_INITIALIZER;
static linux_wait_queue_t timer_queue;   /* readers poll it; timer callbacks defer the wake-up */
static wait_queue_t timer_wait_queue = WAIT_QUEUE_INITIALIZER;
static volatile int timer_changed;
static int timer_thread_started;        /* under timer_lock */

static uint64_t timer_lock_acquire(void) { return spinlock_acquire_save(&timer_lock); }
static void timer_lock_release(uint64_t flags) { spinlock_release_restore(&timer_lock, flags); }

static uint64_t realtime_now(void) { return system_timer_nanoseconds() + (uint64_t)system_timer_realtime_offset(); }

/* The rest of this section runs under timer_lock. */
static void queue_append(int32_t event, uint32_t value) {
    if (timer.queue_used == TIMER_QUEUE_LENGTH) {
        timer.lost++;
        return;
    }
    timer.queue[(timer.queue_head + timer.queue_used) % TIMER_QUEUE_LENGTH] = (sound_timer_event_t){ event, realtime_now(), value };
    timer.queue_used++;
}

/* Linux snd_timer_user_interrupt / tinterrupt: plain reads merge ticks into the last record, TREAD filters by event. */
static void timer_fire(uint32_t ticks) {
    timer.last_event = realtime_now();
    uint32_t resolution = (uint32_t)timer.resolution;
    if (!timer.timestamp_read) {
        if (timer.queue_used) {
            sound_timer_event_t *last = &timer.queue[(timer.queue_head + timer.queue_used - 1) % TIMER_QUEUE_LENGTH];
            if (last->event == (int32_t)resolution) { last->value += ticks; goto wake; }
        }
        queue_append((int32_t)resolution, ticks);
    } else {
        if ((timer.filter & (1u << SNDRV_TIMER_EVENT_RESOLUTION)) && timer.last_resolution != resolution) {
            queue_append(SNDRV_TIMER_EVENT_RESOLUTION, resolution);
            timer.last_resolution = resolution;
        }
        if (timer.filter & (1u << SNDRV_TIMER_EVENT_TICK)) queue_append(SNDRV_TIMER_EVENT_TICK, ticks);
    }
wake:
    linux_wait_queue_wake_deferred(&timer_queue, POLLIN);
}

/* TREAD clients that asked for them get START/STOP/CONTINUE/PAUSE records too. */
static void timer_control_event(int32_t event) {
    if (!timer.timestamp_read || !(timer.filter & (1u << event))) return;
    queue_append(event, (uint32_t)timer.resolution);
    linux_wait_queue_wake_deferred(&timer_queue, POLLIN);
}

static int timer_condition(void *context) {
    (void)context;
    return timer_changed;
}

static int system_timer_armed(void) { return timer.running && timer.source == TIMER_SOURCE_SYSTEM; }

/* Runs only once the system timer was first started; sleeps without a deadline while it is stopped. */
static void timer_thread(void) {
    for (;;) {
        uint64_t flags = timer_lock_acquire();
        uint64_t deadline_tick = system_timer_armed()
            ? (timer.next_expiry + SYSTEM_TIMER_NANOSECONDS_PER_TICK - 1) / SYSTEM_TIMER_NANOSECONDS_PER_TICK : 0;
        timer_lock_release(flags);
        wait_queue_wait_timeout(&timer_wait_queue, timer_condition, NULL, deadline_tick);
        timer_changed = 0;
        flags = timer_lock_acquire();
        if (system_timer_armed() && system_timer_nanoseconds() >= timer.next_expiry) {
            timer_fire(timer.ticks);
            timer.next_expiry += timer.ticks * timer.resolution;
            if (!(timer.flags & SNDRV_TIMER_FLG_AUTO)) timer.running = 0;
        }
        timer_lock_release(flags);
    }
}

static void timer_thread_notify(void) {
    timer_changed = 1;
    wait_queue_wake_all(&timer_wait_queue);
}

void sound_timer_pcm_period(sound_card_t *card, int direction, uint64_t period_nanoseconds) {
    uint64_t flags = timer_lock_acquire();
    if (timer.running && timer.source == TIMER_SOURCE_PCM && timer.card == card && timer.direction == direction) {
        timer.resolution = period_nanoseconds;
        if (++timer.pcm_periods >= timer.ticks) {
            timer_fire(timer.pcm_periods);
            timer.pcm_periods = 0;
            if (!(timer.flags & SNDRV_TIMER_FLG_AUTO)) timer.running = 0;
        }
    }
    timer_lock_release(flags);
}

/* Timers in Linux sort order: the global system timer, then one PCM timer per card stream. */
static int timer_list_length(void) {
    int length = 1;
    for (int index = 0; index < SOUND_CARD_MAXIMUM; index++) {
        sound_card_t *card = sound_card_get(index);
        if (!card) continue;
        for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) length += card->streams[direction] != NULL;
        sound_card_put(card);
    }
    return length;
}

static void timer_list_entry(int position, struct snd_timer_id *id, sound_card_t **card, int *direction) {
    *id = (struct snd_timer_id){ SNDRV_TIMER_CLASS_GLOBAL, SNDRV_TIMER_SCLASS_NONE, -1, SNDRV_TIMER_GLOBAL_SYSTEM, 0 };
    *card = NULL;
    *direction = 0;
    for (int index = 0; index < SOUND_CARD_MAXIMUM; index++) {
        sound_card_t *candidate = sound_card_get(index);
        if (!candidate) continue;
        for (int stream = 0; stream < SOUND_DIRECTION_COUNT; stream++) {
            if (!candidate->streams[stream] || --position > 0 || position < 0) continue;
            *id = (struct snd_timer_id){ SNDRV_TIMER_CLASS_PCM, SNDRV_TIMER_SCLASS_NONE, index, 0, stream };
            *card = candidate;   /* no reference: sound_timer_card_removed clears it at the unplug */
            *direction = stream;
        }
        sound_card_put(candidate);
    }
}

void sound_timer_card_removed(sound_card_t *card) {
    uint64_t flags = timer_lock_acquire();
    if (timer.card == card) {
        timer.card = NULL;
        timer.running = 0;
        timer.source = TIMER_SOURCE_NONE;
    }
    timer_lock_release(flags);
}

static int timer_list_find(const struct snd_timer_id *wanted) {
    for (int position = 0; position < timer_list_length(); position++) {
        struct snd_timer_id id;
        sound_card_t *card;
        int direction;
        timer_list_entry(position, &id, &card, &direction);
        if (id.dev_class == wanted->dev_class && id.card == wanted->card && id.device == wanted->device && id.subdevice == wanted->subdevice)
            return position;
    }
    return -1;
}

static int64_t timer_next_device(uint64_t argument) {
    struct snd_timer_id id;
    if (copy_from_user(&id, argument, sizeof(id))) return -EFAULT;
    int position = timer_list_length();
    if (id.dev_class < 0) position = 0;
    else if (timer_list_find(&id) >= 0) position = timer_list_find(&id) + 1;
    sound_card_t *card;
    int direction;
    if (position >= timer_list_length()) id.dev_class = SNDRV_TIMER_CLASS_NONE;
    else timer_list_entry(position, &id, &card, &direction);
    return copy_to_user(argument, &id, sizeof(id));
}

/* A card unplugged meanwhile is caught under the lock: it turns disconnected before sound_timer_card_removed runs. */
static int64_t timer_select(uint64_t argument) {
    struct snd_timer_select select;
    if (copy_from_user(&select, argument, sizeof(select))) return -EFAULT;
    int position = timer_list_find(&select.id);
    if (position < 0) return -ENODEV;
    struct snd_timer_id id;
    sound_card_t *card;
    int direction;
    timer_list_entry(position, &id, &card, &direction);
    sound_card_t *present = card ? sound_card_get(id.card) : NULL;
    if (card && present != card) {
        if (present) sound_card_put(present);
        return -ENODEV;
    }
    uint64_t flags = timer_lock_acquire();
    int gone = card && __atomic_load_n(&card->disconnected, __ATOMIC_ACQUIRE);
    if (gone) {
        timer_lock_release(flags);
        sound_card_put(present);
        return -ENODEV;
    }
    timer.card = card;
    timer.direction = direction;
    timer.source = card ? TIMER_SOURCE_PCM : TIMER_SOURCE_SYSTEM;
    timer.running = 0;
    timer.resolution = card ? 0 : SYSTEM_TIMER_NANOSECONDS_PER_TICK;
    timer.queue_used = 0;
    timer_lock_release(flags);
    if (present) sound_card_put(present);
    return 0;
}

static int64_t timer_info(uint64_t argument) {
    struct snd_timer_info info;
    sound_bytes_zero(&info, sizeof(info));
    uint64_t flags = timer_lock_acquire();
    int source = timer.source;
    info.card = timer.card ? timer.card->index : -1;
    info.resolution = timer.resolution;
    timer_lock_release(flags);
    if (source == TIMER_SOURCE_NONE) return -EBADFD;
    sound_text_copy(info.id, info.card >= 0 ? "PCM" : "system", sizeof(info.id));
    sound_text_copy(info.name, info.card >= 0 ? "PCM period timer" : "system timer", sizeof(info.name));
    return copy_to_user(argument, &info, sizeof(info));
}

static int64_t timer_params(uint64_t argument) {
    struct snd_timer_params params;
    if (copy_from_user(&params, argument, sizeof(params))) return -EFAULT;
    if (params.ticks < 1) return -EINVAL;
    if (params.queue_size && (params.queue_size < TIMER_QUEUE_MINIMUM || params.queue_size > TIMER_QUEUE_MAXIMUM)) return -EINVAL;
    uint64_t flags = timer_lock_acquire();
    int source = timer.source;
    if (source != TIMER_SOURCE_NONE) {
        timer.flags = params.flags;
        timer.ticks = params.ticks;
        timer.filter = params.filter;
        timer.queue_used = 0;
        timer.lost = 0;
    }
    timer_lock_release(flags);
    return source == TIMER_SOURCE_NONE ? -EBADFD : 0;
}

static int64_t timer_status(uint64_t argument) {
    struct snd_timer_status status;
    sound_bytes_zero(&status, sizeof(status));
    uint64_t flags = timer_lock_acquire();
    int source = timer.source;
    status.tstamp.tv_sec = (int64_t)(timer.last_event / TIMER_NANOSECONDS_PER_SECOND);
    status.tstamp.tv_nsec = (int64_t)(timer.last_event % TIMER_NANOSECONDS_PER_SECOND);
    status.resolution = (uint32_t)timer.resolution;
    status.lost = timer.lost;
    status.queue = timer.queue_used;
    timer_lock_release(flags);
    if (source == TIMER_SOURCE_NONE) return -EBADFD;
    return copy_to_user(argument, &status, sizeof(status));
}

static int64_t timer_start(int event) {
    uint64_t flags = timer_lock_acquire();
    int source = timer.source, start_thread = 0;
    if (source != TIMER_SOURCE_NONE) {
        if (!timer.ticks) timer.ticks = 1;
        timer.running = 1;
        timer.pcm_periods = 0;
        timer_control_event(event);
    }
    if (source == TIMER_SOURCE_SYSTEM) {
        timer.next_expiry = system_timer_nanoseconds() + timer.ticks * timer.resolution;
        start_thread = !timer_thread_started;
        timer_thread_started = 1;
    }
    timer_lock_release(flags);
    if (source == TIMER_SOURCE_NONE) return -EBADFD;
    if (start_thread) kernel_thread_start(timer_thread);
    if (source == TIMER_SOURCE_SYSTEM) timer_thread_notify();
    return 0;
}

static int64_t timer_stop(int event) {
    uint64_t flags = timer_lock_acquire();
    int source = timer.source, thread_started = timer_thread_started;
    if (source != TIMER_SOURCE_NONE) {
        timer.running = 0;
        timer_control_event(event);
    }
    timer_lock_release(flags);
    if (source == TIMER_SOURCE_NONE) return -EBADFD;
    if (thread_started) timer_thread_notify();
    return 0;
}

static int64_t timer_timestamp_read_set(uint64_t argument) {
    int32_t value;
    if (copy_from_user(&value, argument, sizeof(value))) return -EFAULT;
    uint64_t flags = timer_lock_acquire();
    int running = timer.running;
    if (!running) {
        timer.timestamp_read = value != 0;
        timer.queue_used = 0;
    }
    timer_lock_release(flags);
    return running ? -EBUSY : 0;
}

static int64_t timer_ioctl(vnode_t *vnode, uint64_t request, uint64_t argument) {
    (void)vnode;
    int32_t value;
    switch ((uint32_t)request) {
    case SNDRV_TIMER_IOCTL_PVERSION:
        value = SNDRV_TIMER_VERSION;
        return copy_to_user(argument, &value, sizeof(value));
    case SNDRV_TIMER_IOCTL_NEXT_DEVICE: return timer_next_device(argument);
    case SNDRV_TIMER_IOCTL_TREAD_OLD:
    case SNDRV_TIMER_IOCTL_TREAD64:     return timer_timestamp_read_set(argument);
    case SNDRV_TIMER_IOCTL_SELECT:      return timer_select(argument);
    case SNDRV_TIMER_IOCTL_INFO:        return timer_info(argument);
    case SNDRV_TIMER_IOCTL_PARAMS:      return timer_params(argument);
    case SNDRV_TIMER_IOCTL_STATUS:      return timer_status(argument);
    case SNDRV_TIMER_IOCTL_START:       return timer_start(SNDRV_TIMER_EVENT_START);
    case SNDRV_TIMER_IOCTL_CONTINUE:    return timer_start(SNDRV_TIMER_EVENT_CONTINUE);
    case SNDRV_TIMER_IOCTL_STOP:        return timer_stop(SNDRV_TIMER_EVENT_STOP);
    case SNDRV_TIMER_IOCTL_PAUSE:       return timer_stop(SNDRV_TIMER_EVENT_PAUSE);
    default:                            return -ENOTTY;
    }
}

/* Under timer_lock: at most TIMER_QUEUE_LENGTH records into the read's kernel buffer. */
static uint64_t timer_records_take(void *buffer, uint64_t length, uint64_t record) {
    uint64_t copied = 0;
    while (timer.queue_used && copied + record <= length) {
        const sound_timer_event_t *event = &timer.queue[timer.queue_head];
        if (timer.timestamp_read) {
            struct snd_timer_tread entry = { event->event, { (int64_t)(event->nanoseconds / TIMER_NANOSECONDS_PER_SECOND),
                                             (int64_t)(event->nanoseconds % TIMER_NANOSECONDS_PER_SECOND) }, event->value };
            sound_bytes_copy((uint8_t *)buffer + copied, &entry, sizeof(entry));
        } else {
            struct snd_timer_read entry = { (uint32_t)event->event, event->value };
            sound_bytes_copy((uint8_t *)buffer + copied, &entry, sizeof(entry));
        }
        timer.queue_head = (timer.queue_head + 1) % TIMER_QUEUE_LENGTH;
        timer.queue_used--;
        copied += record;
    }
    return copied;
}

/* Never blocks: alsa-lib polls the timer before reading it. */
static int64_t timer_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    uint64_t flags = timer_lock_acquire();
    uint64_t record = timer.timestamp_read ? sizeof(struct snd_timer_tread) : sizeof(struct snd_timer_read);
    int64_t result = length < record ? -EINVAL : (!timer.queue_used ? -EAGAIN : (int64_t)timer_records_take(buffer, length, record));
    timer_lock_release(flags);
    return result;
}

static int timer_poll(vnode_t *vnode, int events, poll_table_t *table) {
    (void)vnode; (void)events;
    poll_wait(table, &timer_queue);
    uint64_t flags = timer_lock_acquire();
    int ready = timer.queue_used ? POLLIN | POLLRDNORM : 0;
    timer_lock_release(flags);
    return ready;
}

/* One client at a time: device files have no per-open state yet (see docs/drivers/audio.md). */
static int timer_open(vnode_t *vnode, struct open_file *file) {
    (void)vnode;
    uint64_t flags = timer_lock_acquire();
    int busy = timer.open;
    if (!busy) {
        sound_bytes_zero(&timer, sizeof(timer));
        timer.open = 1;
        timer.ticks = 1;
    }
    timer_lock_release(flags);
    if (busy) return -EBUSY;
    sound_file_attach(file);
    return 0;
}

static void timer_close(vnode_t *vnode, struct open_file *file) {
    (void)vnode; (void)file;
    uint64_t flags = timer_lock_acquire();
    timer.running = 0;
    timer.open = 0;
    int thread_started = timer_thread_started;
    timer_lock_release(flags);
    if (thread_started) timer_thread_notify();
}

static vnode_ops_t timer_operations = {
    .open = timer_open, .close = timer_close, .read = timer_read, .poll = timer_poll, .ioctl = timer_ioctl,
};

int sound_timer_create(void *directory, device_t *device) {
    return sound_node_create(&(sound_node_t){ directory, "timer", &timer_operations, NULL, device, NULL, SOUND_MINOR_TIMER });
}
