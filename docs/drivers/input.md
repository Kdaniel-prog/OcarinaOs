# Input: evdev nodes and the HID report parser

Code: `kernel/drivers/input/` (PS/2 keyboard and mouse, `evdev.c`), `kernel/drivers/usb/hid/usb_hid.c`, `kernel/drivers/usb/hid/hid_report.c`.
Status matrix: [../hardware.md](../hardware.md).

## Two paths today
- **Keyboard and pointer (`/dev/input/event0`, `event1`)**: PS/2 and USB boot-protocol keyboards and mice feed
  `keyboard_process_scancode()` and `mouse_process_motion()`, and devfs serves both nodes ([../filesystems.md](../kernel/filesystems.md)).
  INP-1 replaces this with one real evdev node per device.
- **Every other HID device (`/dev/input/event2` to `event31`)**: gamepads, joysticks, wheels, tablets, pens. Each
  device gets its own node from `evdev.c`, with the capabilities that its report descriptor declares. The ACPI power
  and sleep buttons (`KEY_POWER`, `KEY_SLEEP`) and the lid switch (`EV_SW` `SW_LID`) register first, so on QEMU the power button is `event2`
  ([platform.md](platform.md#buttons-halplatformacpi_eventsc)).

## evdev nodes (`kernel/drivers/input/evdev/evdev.c`)
A driver builds a device and then registers it:

```c
evdev_device_t *device = evdev_create("USB HID 0627:0001", BUS_USB, vendor, product);
evdev_set_capability(device, EV_KEY, BTN_LEFT);
evdev_set_axis(device, ABS_X, 0, 32767, 0, 0);      /* also sets the EV_ABS capability */
evdev_register(device);                              /* creates /dev/input/eventN and logs it */
evdev_emit(device, EV_ABS, ABS_X, 1200);             /* thread context; EV_SYN wakes readers */
evdev_unregister(device);                            /* hot-unplug */
```

- Events are Linux `struct input_event` (24 bytes) with `CLOCK_MONOTONIC` timestamps, in a 64-event ring per
  device. On overflow the ring is emptied and a `SYN_DROPPED` event is queued, as in Linux.
- `read` never blocks (`-EAGAIN` when empty). Readers poll first, as libevdev and the compositor do. Poll reports
  `POLLIN`. `EV_SYN` asks the kernel services thread to wake pollers.
- Locking: a spinlock per device (interrupts off) guards the ring and the key, switch and axis state, which the
  emitting interrupt handlers and the readers share. The node's operations are `lock_free`: no kernel lock
  ([filesystems.md](../kernel/filesystems.md#locking)). Node numbers are claimed atomically.
- Ioctls: `EVIOCGVERSION`, `EVIOCGID`, `EVIOCGNAME`, `EVIOCGPHYS` and `EVIOCGUNIQ` (`-ENOENT`), `EVIOCGPROP`,
  `EVIOCGKEY`, `EVIOCGLED`, `EVIOCGSND`, `EVIOCGSW` (switch state, `EV_SW`), `EVIOCGBIT` for every type, `EVIOCGABS` with real absinfo
  (value, minimum, maximum, fuzz, flat), and `EVIOCGRAB` and `EVIOCSCLOCKID` (accepted, no effect).
- Unplug unlinks the node and marks the device gone. Open descriptors first read the events still queued, which
  include the key releases a Linux input device sends on its way out (Bluetooth keyboards,
  [bluetooth.md](bluetooth.md#input-h36)), then get `-ENODEV`; poll reports `POLLERR | POLLHUP` (with `POLLIN`
  while events remain). Linux evdev returns `-ENODEV` at once and leaves the releases to libinput; OcarinaOs has one
  ring per device and programs (games) that read evdev directly, so it hands them over instead.
  The memory is freed when the last descriptor closes.
- Registration logs the axes and the key count, for example
  `[evdev] /dev/input/event3: USB HID 0627:0001 abs 0=0..32767, 1=0..32767, 3 keys`.
- The node is `13:64+N`. sysfs follows Linux: `<USB interface>/input/inputN` (class `input`: `name`, `phys`, `uniq`,
  `properties`, `id/{bustype,vendor,product,version}`, `capabilities/{ev,key,rel,abs}` as `input_print_bitmap`
  prints them, uevent `PRODUCT`, `NAME`, `PROP`, `EV`, `KEY`, `REL`, `ABS`) with the child `eventN` (`dev`,
  `DEVNAME=input/eventN`), which udev's `input_id` builtin and libinput read.

## HID report descriptor parser (`kernel/drivers/usb/hid/hid_report.c`)
`hid_report_parse()` walks the items of a report descriptor: the global state (usage page, logical range, report
size, count and ID, push and pop), the local state (usages and usage ranges), application collections and Input
items. Every non-constant Input item becomes a `hid_field_t` with its bit offset per report ID. Output and Feature
items are skipped.

Mapping follows Linux `hid-input.c` (`hidinput_configure_usage`) for the usages games and tablets use:

| HID usage | evdev |
|-----------|-------|
| Button page, gamepad application | `BTN_GAMEPAD` + n (buttons 1-16), then `BTN_TRIGGER_HAPPY` |
| Button page, joystick application | `BTN_JOYSTICK` + n (buttons 1-16), then `BTN_TRIGGER_HAPPY` |
| Button page, mouse or pointer application | `BTN_MOUSE` + n |
| Button page, other applications | `BTN_MISC` + n |
| Generic Desktop X, Y, Z, Rx, Ry, Rz, Slider, Dial, Wheel | `ABS_X` to `ABS_WHEEL` (absolute) or `REL_*` (relative) |
| Generic Desktop Hat switch | `ABS_HAT0X` and `ABS_HAT0Y`, range -1..1, 8 directions + null |
| Simulation Rudder, Throttle, Accelerator, Brake, Steering | `ABS_RUDDER`, `ABS_THROTTLE`, `ABS_GAS`, `ABS_BRAKE`, `ABS_WHEEL` |
| Digitizer Tip switch, In range, Barrel switch, Tip pressure | `BTN_TOUCH`, `BTN_TOOL_PEN`, `BTN_STYLUS`, `ABS_PRESSURE` |

- An axis takes the field's logical range as minimum and maximum. On joystick and gamepad applications it also
  gets `fuzz = range >> 8` and `flat = range >> 4`, as Linux sets them.
- A code is claimed once per device: a second usage that maps to the same code stays unmapped, like Linux without
  `HID_QUIRK_INCREMENT_USAGE_ON_DUPLICATE`.
- Button arrays (non-variable fields) declare every button that their logical range can select.

`hid_report_decode()` reads one input report (after its report ID byte), sign-extends values whose logical minimum is
negative, emits only the values that changed (relative axes on every non-zero value) and ends with `SYN_REPORT`.

**Self-test**: at USB thread start, `hid_report_self_test()` parses a recorded DragonRise generic USB joystick
descriptor (0079:0006, the controller inside most cheap USB gamepads). It checks the mapping against what Linux
reports for that device (6 axes including the hat, 12 buttons), then decodes a sample report and prints
`[USB] HID report parser self-test: joystick mapped like Linux`.

## Limits
- At most 32 Input fields per device and 16 mapped usages per field. Report descriptors are at most one page.
  Logical ranges are handled in 64-bit arithmetic and button arrays are bounded by the key range, so a hostile
  descriptor (for example Logical Maximum 0x7FFFFFFF) cannot overflow or loop for long; the self-test parses one.
- Not mapped yet: keyboard and consumer pages on report-protocol devices (multimedia keys), multi-touch (contact
  IDs, `ABS_MT_*`), battery strength, LEDs and force feedback (Output reports).
- Vendor drivers: Xbox controllers use the vendor class (xpad, INP-2). DualShock and DualSense are HID class and
  get the generic mapping, but without their vendor-specific button order (Linux `hid-sony`, `hid-playstation`).
