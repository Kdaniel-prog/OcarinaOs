/* kernel/drivers/audio/alsa/sound_card.c — sound card registry, /dev/snd nodes and the deferred sound service (see docs/drivers/audio.md). */
#include "sound_card.h"
#include "drivers/audio/hda/hda.h"
#include "drivers/audio/virtio/virtio_sound.h"
#include "hal/platform/serial.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "core/kernel_services.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

static sound_card_t *cards[SOUND_CARD_MAXIMUM];
static int registered_cards;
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

int sound_card_count(void) { return registered_cards; }

sound_card_t *sound_card_at(int index) { return (index >= 0 && index < registered_cards) ? cards[index] : NULL; }

#define SOUND_MAJOR 116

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

static int card_device_add(sound_card_t *card) {
    text_t name = TEXT_INITIALIZER(card->device.name);
    text_append(&name, "card");
    text_append_decimal(&name, (uint64_t)card->index);
    card->device.parent = card->parent;
    card->device.class = &sound_class;
    return device_add(&card->device) ? 0 : -1;
}

int sound_card_register(sound_card_t *card) {
    if (registered_cards == SOUND_CARD_MAXIMUM) return -1;
    if (!sound_directory) {
        vnode_t *device_directory;
        if (vfs_lookup("/dev", &device_directory) != 0) return -1;
        sound_directory = ramfs_mkdir(device_directory, "snd");
        vnode_release(device_directory);
        if (!sound_directory || sound_timer_create(sound_directory, &timer_device) != 0) return -1;
    }
    card->index = registered_cards;
    card->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    if (card_device_add(card) != 0) return -1;
    if (sound_control_create(card, sound_directory) != 0) return -1;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (card->has_direction[direction] && sound_pcm_create(card, direction, sound_directory) != 0) return -1;
    cards[registered_cards++] = card;
    serial_puts("[ALSA] card ");
    serial_put_decimal((uint64_t)card->index);
    serial_puts(": ");
    serial_puts(card->name);
    serial_puts(card->has_direction[SOUND_DIRECTION_PLAYBACK] ? ", playback" : "");
    serial_puts(card->has_direction[SOUND_DIRECTION_CAPTURE] ? ", capture" : "");
    serial_puts(", ");
    serial_put_decimal((uint64_t)card->control_count);
    serial_puts(" mixer controls\n");
    return 0;
}

void sound_card_interrupt(void) {
    kernel_services_request(KERNEL_SERVICE_SOUND);
}

void sound_service(void) {
    for (int index = 0; index < registered_cards; index++) {
        sound_card_t *card = cards[index];
        sleep_lock_acquire(&card->lock);
        if (card->operations->service) card->operations->service(card);
        for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
            if (card->streams[direction]) sound_pcm_service(card, direction);
        sleep_lock_release(&card->lock);
    }
}

void sound_initialize(void) {
    hda_initialize();
    virtio_sound_initialize();
}
