/* kernel/drivers/audio/alsa/sound_control.c — /dev/snd/controlC<n>: card info, mixer elements with dB TLVs, PCM device enumeration (see docs/drivers/audio.md). */
#include "sound_card.h"
#include "alsa_uapi.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "mm/heap/heap.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define CONTROL_TLV_WORDS     4          /* type, length, minimum, step */
#define CONTROL_NO_DEVICE     (-1)

static int control_name_equal(const uint8_t *first, const char *second) {
    while (*first && *first == (uint8_t)*second) { first++; second++; }
    return *first == (uint8_t)*second;
}

static int32_t control_interface(const sound_control_t *control) {
    return control->is_jack ? SNDRV_CTL_ELEM_IFACE_CARD : SNDRV_CTL_ELEM_IFACE_MIXER;
}

static void element_id_fill(const sound_card_t *card, int index, struct snd_ctl_elem_id *id) {
    sound_bytes_zero(id, sizeof(*id));
    id->numid = (uint32_t)index + 1;
    id->iface = control_interface(&card->controls[index]);
    sound_text_copy(id->name, card->controls[index].name, sizeof(id->name));
}

/* Linux snd_ctl_find_id: a numid wins, otherwise interface + name + index. */
static int element_find(const sound_card_t *card, const struct snd_ctl_elem_id *id) {
    if (id->numid) return id->numid <= (uint32_t)card->control_count ? (int)id->numid - 1 : -1;
    if (id->index != 0) return -1;
    for (int index = 0; index < card->control_count; index++)
        if (id->iface == control_interface(&card->controls[index]) && control_name_equal(id->name, card->controls[index].name)) return index;
    return -1;
}

static int64_t control_card_info(const sound_card_t *card, uint64_t argument) {
    struct snd_ctl_card_info info;
    sound_bytes_zero(&info, sizeof(info));
    info.card = card->index;
    sound_text_copy(info.id, card->driver, sizeof(info.id));
    sound_text_copy(info.driver, card->driver, sizeof(info.driver));
    sound_text_copy(info.name, card->name, sizeof(info.name));
    sound_text_copy(info.longname, card->long_name, sizeof(info.longname));
    sound_text_copy(info.mixername, card->mixer_name, sizeof(info.mixername));
    return copy_to_user(argument, &info, sizeof(info));
}

static int64_t control_element_list(const sound_card_t *card, uint64_t argument) {
    struct snd_ctl_elem_list list;
    if (copy_from_user(&list, argument, sizeof(list))) return -EFAULT;
    list.count = (uint32_t)card->control_count;
    list.used = 0;
    for (uint32_t index = list.offset; index < list.count && list.used < list.space; index++, list.used++) {
        struct snd_ctl_elem_id id;
        element_id_fill(card, (int)index, &id);
        if (copy_to_user(list.pids + list.used * sizeof(id), &id, sizeof(id))) return -EFAULT;
    }
    return copy_to_user(argument, &list, sizeof(list));
}

static int64_t control_element_info(const sound_card_t *card, uint64_t argument) {
    struct snd_ctl_elem_info info;
    if (copy_from_user(&info, argument, sizeof(info))) return -EFAULT;
    int index = element_find(card, &info.id);
    if (index < 0) return -ENOENT;
    const sound_control_t *control = &card->controls[index];
    sound_bytes_zero(&info, sizeof(info));
    element_id_fill(card, index, &info.id);
    info.type = control->is_switch ? SNDRV_CTL_ELEM_TYPE_BOOLEAN : SNDRV_CTL_ELEM_TYPE_INTEGER;
    info.access = control->is_jack ? SNDRV_CTL_ELEM_ACCESS_READ
                                   : SNDRV_CTL_ELEM_ACCESS_READ | SNDRV_CTL_ELEM_ACCESS_WRITE | (control->is_switch ? 0 : SNDRV_CTL_ELEM_ACCESS_TLV_READ);
    info.count = 1;
    info.owner = -1;
    info.value.integer.max = control->is_switch ? 1 : control->maximum;
    info.value.integer.step = control->is_switch ? 0 : 1;
    return copy_to_user(argument, &info, sizeof(info));
}

static int64_t control_element_transfer(sound_card_t *card, struct snd_ctl_elem_value *value, int write) {
    int index = element_find(card, &value->id);
    if (index < 0) return -ENOENT;
    sound_control_t *control = &card->controls[index];
    if (write && control->is_jack) return -EPERM;
    if (write) {
        int64_t requested = value->value.integer[0];
        int32_t maximum = control->is_switch ? 1 : control->maximum;
        if (requested < 0 || requested > maximum) return -EINVAL;
        if (control->value != (int32_t)requested) {
            control->value = (int32_t)requested;
            if (card->operations->control_apply) card->operations->control_apply(card, control);
        }
    }
    element_id_fill(card, index, &value->id);
    sound_bytes_zero(&value->value, sizeof(value->value));
    value->value.integer[0] = control->value;
    return 0;
}

/* The 1224-byte request lives on the heap: too big for a kernel stack, and a static copy would be shared by every card. */
static int64_t control_element_value(sound_card_t *card, uint64_t argument, int write) {
    struct snd_ctl_elem_value *value = kmalloc(sizeof(*value));
    if (!value) return -ENOMEM;
    int64_t result = copy_from_user(value, argument, sizeof(*value)) ? -EFAULT : control_element_transfer(card, value, write);
    if (result == 0) result = copy_to_user(argument, value, sizeof(*value));
    kfree(value);
    return result;
}

static int64_t control_tlv_read(const sound_card_t *card, uint64_t argument) {
    struct snd_ctl_tlv header;
    if (copy_from_user(&header, argument, sizeof(header))) return -EFAULT;
    if (!header.numid || header.numid > (uint32_t)card->control_count) return -ENOENT;
    const sound_control_t *control = &card->controls[header.numid - 1];
    if (control->is_switch) return -ENXIO;
    uint32_t tlv[CONTROL_TLV_WORDS] = { SNDRV_CTL_TLVT_DB_SCALE, 2 * sizeof(uint32_t), (uint32_t)control->decibel_minimum,
                                        (uint32_t)control->decibel_step };
    if (header.length < sizeof(tlv)) return -ENOMEM;
    return copy_to_user(argument + sizeof(header), tlv, sizeof(tlv));
}

static int64_t write_integer(uint64_t argument, int32_t value) {
    return copy_to_user(argument, &value, sizeof(value));
}

static int64_t control_ioctl_locked(sound_card_t *card, uint64_t request, uint64_t argument) {
    int32_t device;
    switch ((uint32_t)request) {
    case SNDRV_CTL_IOCTL_PVERSION:         return write_integer(argument, SNDRV_CTL_VERSION);
    case SNDRV_CTL_IOCTL_CARD_INFO:        return control_card_info(card, argument);
    case SNDRV_CTL_IOCTL_ELEM_LIST:        return control_element_list(card, argument);
    case SNDRV_CTL_IOCTL_ELEM_INFO:        return control_element_info(card, argument);
    case SNDRV_CTL_IOCTL_ELEM_READ:        return control_element_value(card, argument, 0);
    case SNDRV_CTL_IOCTL_ELEM_WRITE:       return control_element_value(card, argument, 1);
    case SNDRV_CTL_IOCTL_TLV_READ:         return control_tlv_read(card, argument);
    case SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS: return copy_from_user(&device, argument, sizeof(device)) ? -EFAULT : 0;
    case SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE:
        if (copy_from_user(&device, argument, sizeof(device))) return -EFAULT;
        return write_integer(argument, device < 0 ? 0 : CONTROL_NO_DEVICE);
    case SNDRV_CTL_IOCTL_PCM_INFO:         return sound_pcm_card_info(card, argument);
    case SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE: return 0;
    case SNDRV_CTL_IOCTL_HWDEP_NEXT_DEVICE:
    case SNDRV_CTL_IOCTL_RAWMIDI_NEXT_DEVICE: return write_integer(argument, CONTROL_NO_DEVICE);
    case SNDRV_CTL_IOCTL_POWER_STATE:      return write_integer(argument, SNDRV_CTL_POWER_D0);
    default:                               return -ENOTTY;
    }
}

/* Element writes sleep on codec verbs, so the card lock keeps them apart from the card's PCM ioctls. */
static int64_t control_ioctl(vnode_t *vnode, uint64_t request, uint64_t argument) {
    sound_card_t *card = vnode->private;
    sleep_lock_acquire(&card->lock);
    int64_t result = card->disconnected ? -ENODEV : control_ioctl_locked(card, request, argument);
    sleep_lock_release(&card->lock);
    return result;
}

/* Control events are not queued yet (jack changes included), so there is nothing to read: see docs/drivers/audio.md. */
static int64_t control_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)buffer; (void)offset; (void)length;
    return -EAGAIN;
}

/* Without an event queue only an unplug wakes a poller. */
static int control_poll(vnode_t *vnode, int events, struct poll_table *table) {
    (void)events;
    sound_card_t *card = vnode->private;
    poll_wait(table, &card->control_queue);
    return __atomic_load_n(&card->disconnected, __ATOMIC_ACQUIRE) ? POLLERR | POLLHUP : 0;
}

static int control_open(vnode_t *vnode, struct open_file *file) {
    sound_card_t *card = vnode->private;
    if (__atomic_load_n(&card->disconnected, __ATOMIC_ACQUIRE)) return -ENODEV;
    sound_file_attach(file);
    return 0;
}

static void control_release(vnode_t *vnode) { sound_node_release(vnode, vnode->private); }

static vnode_ops_t control_operations = {
    .open = control_open, .release = control_release, .read = control_read, .poll = control_poll, .ioctl = control_ioctl,
};

int sound_control_create(sound_card_t *card, void *directory) {
    const char name[] = { 'c', 'o', 'n', 't', 'r', 'o', 'l', 'C', (char)('0' + card->index), 0 };
    for (int index = 0; index < card->control_count && card->operations->control_apply; index++)
        card->operations->control_apply(card, &card->controls[index]);
    return sound_node_create(&(sound_node_t){ directory, name, &control_operations, card, &card->control_device, &card->device,
                                              (uint32_t)card->index * SOUND_MINORS_PER_CARD });
}
