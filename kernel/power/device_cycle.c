/* Device suspend, rollback and resume ordering. See docs/drivers/driver-model.md. */
#include "device_cycle.h"
#include "hal/platform/serial.h"
#include <stddef.h>

static int power_failure(const char *message, device_t *device, int error) {
    serial_puts(message);
    serial_puts(device->name);
    serial_puts("\n");
    return error;
}

static int resume_driver(device_t *device) {
    const device_power_operations_t *driver = device->driver ? device->driver->power : NULL;
    if (!driver || !driver->resume) return 0;
    int result = driver->resume(device);
    return result < 0 ? power_failure("[PM] resume failed: ", device, result) : 0;
}

static int device_suspend(device_t *device) {
    const device_power_operations_t *driver = device->driver ? device->driver->power : NULL;
    const device_power_operations_t *bus = device->bus ? device->bus->power : NULL;
    if (driver && driver->suspend) {
        int result = driver->suspend(device);
        if (result < 0) return power_failure("[PM] suspend failed: ", device, result);
    }
    if (bus && bus->suspend) {
        int result = bus->suspend(device);
        if (result < 0) {
            if (driver && driver->suspend) resume_driver(device);
            return power_failure("[PM] bus suspend failed: ", device, result);
        }
    }
    device->suspended = 1;
    return 0;
}

static int device_resume(device_t *device) {
    const device_power_operations_t *bus = device->bus ? device->bus->power : NULL;
    device->suspended = 0;
    if (bus && bus->resume) {
        int result = bus->resume(device);
        if (result < 0) return power_failure("[PM] bus resume failed: ", device, result);
    }
    return resume_driver(device);
}

int device_power_cycle(device_t *first, device_t *last, int (*platform)(void)) {
    int result = 0;
    for (device_t *device = last; device && !result; device = device->power_previous)
        result = device_suspend(device);
    if (!result) serial_puts("[PM] devices suspended\n");
    if (!result && platform) result = platform();
    for (device_t *device = first; device; device = device->power_next) {
        if (!device->suspended) continue;
        int error = device_resume(device);
        if (!result) result = error;
    }
    if (!result) serial_puts("[PM] devices resumed\n");
    return result;
}
