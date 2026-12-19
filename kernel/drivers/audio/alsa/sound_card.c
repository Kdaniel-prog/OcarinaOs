/* kernel/drivers/audio/alsa/sound_card.c — sound card registry, /dev/snd nodes, hot-unplug and the deferred sound service (see docs/drivers/audio.md). */
#include "sound_card.h"
#include "alsa_uapi.h"
#include "drivers/audio/hda/hda.h"
#include "drivers/audio/virtio/virtio_sound.h"
#include "hal/platform/serial.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/heap/heap.h"
#include "core/kernel_services.h"
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/file/fd.h"
#include <stddef.h>

#define SOUND_MAJOR             116
#define SOUND_PATH_PREFIX       "/dev/snd/"
#define SOUND_PATH_LENGTH       32


static sound_card_t *cards[SOUND_CARD_MAXIMUM];
static spinlock_t cards_lock = SPINLOCK_INITIALIZER;                  /* cards[]: lookups take their reference under it */
static sleep_lock_t registration_lock = SLEEP_LOCK_INITIALIZER;       /* /dev/snd creation, slot choice, node names */
static vnode_t *sound_directory;

void sound_bytes_copy(void *destination, const void *source, uint64_t length) {
    uint8_t *to = destination;
    const uint8_t *from = source;
    while (length--) *to++ = *from++;
}

void sound_bytes_zero(void *destination, uint64_t length) {
    uint8_t *to = destination;
    while (length--) *to++ = 0;
}

void sound_text_copy(uint8_t *destination, const char *source, uint64_t capacity) {
    uint64_t length = 0;
    while (source[length] && length + 1 < capacity) { destination[length] = (uint8_t)source[length]; length++; }
    destination[length] = 0;
}

sound_card_t *sound_card_get(int index) {
    if (index < 0 || index >= SOUND_CARD_MAXIMUM) return NULL;
    uint64_t flags = spinlock_acquire_save(&cards_lock);
    sound_card_t *card = cards[index];
    if (card) sound_card_retain(card);
    spinlock_release_restore(&cards_lock, flags);
    return card;
}

static void slot_set(int index, sound_card_t *card) {
    uint64_t flags = spinlock_acquire_save(&cards_lock);
    cards[index] = card;
    spinlock_release_restore(&cards_lock, flags);
}

void sound_card_retain(sound_card_t *card) { __atomic_add_fetch(&card->references, 1, __ATOMIC_ACQ_REL); }

/* The last reference: no node, open file or service pass can reach the card any more. */
void sound_card_put(sound_card_t *card) {
    if (__atomic_sub_fetch(&card->references, 1, __ATOMIC_ACQ_REL)) return;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) sound_pcm_free(card, direction);
    linux_wait_queue_destroy(&card->control_queue);
    if (card->index >= 0) {
        serial_puts("[ALSA] card ");
        serial_put_decimal((uint64_t)card->index);
        serial_puts(" freed\n");
    }
    if (card->operations->card_free) card->operations->card_free(card);
}

static const device_class_t sound_class = { .name = "sound", .node_directory = "snd" };
static device_t timer_device;

int sound_node_create(const sound_node_t *node) {
    vnode_t *vnode = ramfs_create_node(node->directory, node->name, VFS_TYPE_CHR, node->operations, node->private_data);
    if (!vnode || !ramfs_set_access(vnode, DEVICE_GROUP_MODE, DEVICE_GROUP_AUDIO)) return -1;
    vnode->represented_device = vfs_device_encode(SOUND_MAJOR, node->minor);
    text_t name = TEXT_INITIALIZER(node->device->name);
    text_append(&name, node->name);
    node->device->parent = node->parent;
    node->device->class = &sound_class;
    node->device->device_number = vnode->represented_device;
    device_add(node->device);
    return 0;
}

void sound_node_remove(const char *name) {
    char path[SOUND_PATH_LENGTH];
    text_t text = TEXT_INITIALIZER(path);
    text_append(&text, SOUND_PATH_PREFIX);
    text_append(&text, name);
    vfs_unlink(path, 0);
}

/* The node operations lock the card or the timer themselves (docs/drivers/audio.md "Card lock"). */
static int64_t sound_file_read(open_file_t *file, void *buffer, uint64_t count) {
    vnode_t *vnode = file->vnode;
    return vnode->ops->read ? vnode->ops->read(vnode, buffer, 0, count) : -EINVAL;
}

static int sound_file_poll(open_file_t *file, poll_table_t *table) {
    vnode_t *vnode = file->vnode;
    return vnode->ops->poll(vnode, POLLIN | POLLOUT, table);
}

static int64_t sound_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    vnode_t *vnode = file->vnode;
    return vnode->ops->ioctl(vnode, request, argument);
}

static const file_operations_t sound_file_operations = {
    .read = sound_file_read, .poll = sound_file_poll, .ioctl = sound_file_ioctl, .release = vnode_file_release, .lock_free = 1,
};

void sound_file_attach(open_file_t *file) { file->operations = &sound_file_operations; }

/* Like evdev: open files and dentries keep an unlinked node, and the card, until their last reference. */
void sound_node_release(vnode_t *vnode, sound_card_t *card) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    kfree(vnode);
    sound_card_put(card);
}

static int card_device_add(sound_card_t *card) {
    text_t name = TEXT_INITIALIZER(card->device.name);
    text_append(&name, "card");
    text_append_decimal(&name, (uint64_t)card->index);
    card->device.parent = card->parent;
    card->device.class = &sound_class;
    return device_add(&card->device) ? 0 : -1;
}

static int free_slot(void) {
    for (int index = 0; index < SOUND_CARD_MAXIMUM; index++)
        if (!cards[index]) return index;
    return -1;
}

static int directory_create(void) {
    if (sound_directory) return 0;
    vnode_t *device_directory;
    if (vfs_lookup("/dev", &device_directory) != 0) return -1;
    sound_directory = ramfs_mkdir(device_directory, "snd");
    vnode_release(device_directory);
    return sound_directory && sound_timer_create(sound_directory, &timer_device) == 0 ? 0 : -1;
}

static void card_log(const sound_card_t *card) {
    serial_puts("[ALSA] card ");
    serial_put_decimal((uint64_t)card->index);
    serial_puts(": ");
    serial_puts(card->name);
    serial_puts(card->has_direction[SOUND_DIRECTION_PLAYBACK] ? ", playback" : "");
    serial_puts(card->has_direction[SOUND_DIRECTION_CAPTURE] ? ", capture" : "");
    serial_puts(", ");
    serial_put_decimal((uint64_t)card->control_count);
    serial_puts(" mixer controls\n");
}

/* Each node takes a card reference that its release drops, so the card outlives every open file. */
static int card_nodes_create(sound_card_t *card) {
    if (sound_control_create(card, sound_directory) != 0) return -1;
    sound_card_retain(card);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        if (!card->has_direction[direction]) continue;
        if (sound_pcm_create(card, direction, sound_directory) != 0) return -1;
        sound_card_retain(card);
    }
    return 0;
}

/* The card is published once its lock works, so a service pass may already find it while its nodes appear. */
static int card_publish(sound_card_t *card) {
    int slot = free_slot();
    card->index = slot;
    if (slot < 0 || directory_create() != 0 || card_device_add(card) != 0) return -1;
    slot_set(slot, card);
    return 0;
}

int sound_card_register(sound_card_t *card) {
    card->references = 1;
    card->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    card->disconnected = 0;
    sleep_lock_acquire(&registration_lock);
    int published = card_publish(card) == 0;
    int created = published && card_nodes_create(card) == 0;
    sleep_lock_release(&registration_lock);
    if (!published) sound_card_put(card);
    else if (!created) sound_card_disconnect(card);
    else card_log(card);
    return created ? 0 : -1;
}

void sound_card_disconnect(sound_card_t *card) {
    sleep_lock_acquire(&card->lock);
    __atomic_store_n(&card->disconnected, 1, __ATOMIC_RELEASE);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (card->streams[direction]) sound_pcm_disconnect(card, direction);
    sleep_lock_release(&card->lock);
    linux_wait_queue_wake(&card->control_queue, POLLERR | POLLHUP);
    sleep_lock_acquire(&registration_lock);
    slot_set(card->index, NULL);
    sound_timer_card_removed(card);
    device_remove(&card->device);
    char name[SOUND_PATH_LENGTH];
    text_t text = TEXT_INITIALIZER(name);
    text_append(&text, "controlC");
    text_append_decimal(&text, (uint64_t)card->index);
    sound_node_remove(name);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (card->streams[direction]) sound_node_remove(card->pcm_devices[direction].name);
    sleep_lock_release(&registration_lock);
    serial_puts("[ALSA] card ");
    serial_put_decimal((uint64_t)card->index);
    serial_puts(" disconnected\n");
    sound_card_put(card);
}

void sound_card_interrupt(void) {
    kernel_services_request(KERNEL_SERVICE_SOUND);
}

/* The reference keeps a card that is unplugged while this pass waits for its lock. */
void sound_service(void) {
    for (int index = 0; index < SOUND_CARD_MAXIMUM; index++) {
        sound_card_t *card = sound_card_get(index);
        if (!card) continue;
        sleep_lock_acquire(&card->lock);
        if (!card->disconnected) {
            if (card->operations->service) card->operations->service(card);
            for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
                if (card->streams[direction]) sound_pcm_service(card, direction);
        }
        sleep_lock_release(&card->lock);
        sound_card_put(card);
    }
}

void sound_initialize(void) {
    hda_initialize();
    virtio_sound_initialize();
}
