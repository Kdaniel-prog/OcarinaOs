/* kernel/drivers/input/evdev/evdev.h — per-device /dev/input/eventN nodes with the Linux evdev ABI (see docs/drivers/input.md). */
#pragma once
#include <stdint.h>

#define EV_SYN        0x00
#define EV_KEY        0x01
#define EV_REL        0x02
#define EV_ABS        0x03
#define EV_SW         0x05
#define SYN_REPORT    0
#define BUS_USB       0x03

typedef struct evdev_device evdev_device_t;

/* Builds a device that is not visible yet: declare its capabilities, then evdev_register it. */
evdev_device_t *evdev_create(const char *name, uint16_t bus_type, uint16_t vendor, uint16_t product);
void evdev_set_capability(evdev_device_t *device, uint16_t type, uint16_t code);
/* Absolute axis with its Linux input_absinfo range; also sets the EV_ABS capability. */
void evdev_set_axis(evdev_device_t *device, uint16_t code, int32_t minimum, int32_t maximum, int32_t fuzz, int32_t flat);
/* Creates /dev/input/eventN (N from 2; 0 and 1 are the PS/2 keyboard and mouse); frees the device on failure. */
int  evdev_register(evdev_device_t *device);
/* Thread context only. EV_SYN wakes readers; EV_KEY and EV_SW also update the state EVIOCGKEY and EVIOCGSW report. */
void evdev_emit(evdev_device_t *device, uint16_t type, uint16_t code, int32_t value);
/* Some open file reads the device (the power button's kernel fallback asks). */
int  evdev_has_readers(const evdev_device_t *device);
/* Removes the node (or frees a device that was never registered); the memory goes when the last open file closes. */
void evdev_unregister(evdev_device_t *device);
