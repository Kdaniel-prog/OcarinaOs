/* kernel/driver_compatibility/linux/device_bridge.c — kernel side of device_bridge.h: user memory, credentials, signals, poll wake-ups and input devices for the shim (see docs/drivers/bluetooth.md). */
#include "device_bridge.h"
#include "mm/virtual/user_memory.h"
#include "sched/sched.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/credentials/credentials.h"
#include "compatibility/linux/process/wait.h"
#include "drivers/input/evdev/evdev.h"
#include "lib/crypto/random.h"

unsigned long linux_compatibility_user_read(void *destination, const void *user_source, unsigned long length) {
    return copy_from_user(destination, (uint64_t)user_source, length) < 0 ? length : 0;
}

unsigned long linux_compatibility_user_write(void *user_destination, const void *source, unsigned long length) {
    return copy_to_user((uint64_t)user_destination, source, length) < 0 ? length : 0;
}

long linux_compatibility_user_read_string(char *destination, const void *user_source, unsigned long capacity) {
    return copy_string_from_user(destination, (uint64_t)user_source, capacity);
}

int linux_compatibility_capable(int capability) {
    return !linux_current_thread() || capable(capability);
}

int linux_compatibility_process_id(void) {
    const linux_thread_t *thread = linux_current_thread();
    return thread ? linux_pid(thread->process) : 0;
}

int linux_compatibility_signal_pending(void) {
    linux_thread_t *thread = linux_current_thread();
    return thread && (signal_deliverable(thread) || thread->killed);
}

void linux_compatibility_thread_block_interruptible(unsigned long long wake_time) {
    if (linux_current_thread()) linux_sleep_until(wake_time);
    else sched_block_current(wake_time);
}

void linux_compatibility_thread_exit(void) { thread_exit(); }

void linux_compatibility_random_add_input(const void *sample, unsigned long length) { random_add_entropy(sample, length, 1); }

void linux_compatibility_poll_wake(void *queue, unsigned int events) {
    linux_wait_queue_wake(queue, (int)events);
}

void *linux_compatibility_input_create(const linux_compatibility_input_identity_t *identity) {
    return evdev_create(identity->name, identity->bus_type, identity->vendor, identity->product);
}

void linux_compatibility_input_capability(void *device, unsigned int type, unsigned int code) {
    evdev_set_capability(device, (uint16_t)type, (uint16_t)code);
}

void linux_compatibility_input_axis(void *device, const linux_compatibility_input_axis_t *axis) {
    evdev_set_axis(device, (uint16_t)axis->code, axis->minimum, axis->maximum, axis->fuzz, axis->flat);
}

int linux_compatibility_input_register(void *device) { return evdev_register(device); }

void linux_compatibility_input_event(void *device, unsigned int type, unsigned int code, int value) {
    evdev_emit(device, (uint16_t)type, (uint16_t)code, value);
}

void linux_compatibility_input_unregister(void *device) { evdev_unregister(device); }
