/* kernel/driver_compatibility/linux/device/input.c — an input handler that turns every Linux input_dev (HIDP, uhid) into a native /dev/input/eventN, like Linux's evdev handler (see docs/drivers/bluetooth.md, "Input"). */
#include <linux/input.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/random.h>
#include "driver_compatibility/linux/device_bridge.h"
#include "driver_compatibility/linux/kernel_bridge.h"

struct native_input {
    struct input_handle handle;
    void               *device;   /* the native evdev device */
};

/* Event types the native evdev node reports, with the bitmap of codes each declares. */
static void capabilities_declare(void *device, const struct input_dev *input)
{
    static const struct { unsigned int type; unsigned int count; size_t offset; } kinds[] = {
        { EV_KEY, KEY_CNT, offsetof(struct input_dev, keybit) }, { EV_REL, REL_CNT, offsetof(struct input_dev, relbit) },
        { EV_MSC, MSC_CNT, offsetof(struct input_dev, mscbit) }, { EV_SW, SW_CNT, offsetof(struct input_dev, swbit) },
    };
    for (size_t kind = 0; kind < ARRAY_SIZE(kinds); kind++) {
        if (!test_bit(kinds[kind].type, input->evbit))
            continue;
        const unsigned long *bits = (const void *)input + kinds[kind].offset;
        unsigned int code;
        for_each_set_bit(code, bits, kinds[kind].count)
            linux_compatibility_input_capability(device, kinds[kind].type, code);
    }
    if (!test_bit(EV_ABS, input->evbit) || !input->absinfo)
        return;
    unsigned int code;
    for_each_set_bit(code, input->absbit, ABS_CNT) {
        const struct input_absinfo *info = &input->absinfo[code];
        linux_compatibility_input_axis_t axis = { code, info->minimum, info->maximum, info->fuzz, info->flat };
        linux_compatibility_input_axis(device, &axis);
    }
}

static int native_input_connect(struct input_handler *handler, struct input_dev *input, const struct input_device_id *id)
{
    (void)id;
    struct native_input *native = kzalloc(sizeof(*native), GFP_KERNEL);
    if (!native)
        return -ENOMEM;
    linux_compatibility_input_identity_t identity = { input->name ?: "Linux input device", input->id.bustype,
                                                      input->id.vendor, input->id.product };
    native->device = linux_compatibility_input_create(&identity);
    if (!native->device) {
        kfree(native);
        return -ENOMEM;
    }
    capabilities_declare(native->device, input);
    native->handle.dev = input;
    native->handle.handler = handler;
    native->handle.name = "native-evdev";
    int error = input_register_handle(&native->handle);
    if (error)
        goto unregister_node;   // frees the node that was never registered
    if (linux_compatibility_input_register(native->device) < 0) {
        error = -ENOMEM;        // the failed registration freed the node
        goto unregister_handle;
    }
    error = input_open_device(&native->handle);
    if (!error)
        return 0;
    input_unregister_handle(&native->handle);
unregister_node:
    linux_compatibility_input_unregister(native->device);
    kfree(native);
    return error;
unregister_handle:
    input_unregister_handle(&native->handle);
    kfree(native);
    return error;
}

/* The input core sends key releases and a SYN_REPORT to every handle before a device goes away. */
static void native_input_event(struct input_handle *handle, unsigned int type, unsigned int code, int value)
{
    struct native_input *native = container_of(handle, struct native_input, handle);
    linux_compatibility_input_event(native->device, type, code, value);
}

static void native_input_disconnect(struct input_handle *handle)
{
    struct native_input *native = container_of(handle, struct native_input, handle);
    input_close_device(handle);
    linux_compatibility_input_unregister(native->device);
    input_unregister_handle(handle);
    kfree(native);
}

static const struct input_device_id native_input_identifiers[] = {
    { .flags = INPUT_DEVICE_ID_MATCH_EVBIT },   /* an empty event bitmap matches every device */
    { },
};

static struct input_handler native_input_handler = {
    .event = native_input_event,
    .connect = native_input_connect,
    .disconnect = native_input_disconnect,
    .name = "native-evdev",
    .id_table = native_input_identifiers,
};

static int __init native_input_initialize(void)
{
    return input_register_handler(&native_input_handler);
}
module_init(native_input_initialize);

/* Input timing feeds the OcarinaOs random pool, as Linux mixes it into its own. */
void add_input_randomness(unsigned int type, unsigned int code, unsigned int value)
{
    unsigned long long sample[2] = { linux_compatibility_monotonic_nanoseconds(), ((u64)type << 48) ^ ((u64)code << 32) ^ value };
    linux_compatibility_random_add_input(sample, sizeof(sample));
}
