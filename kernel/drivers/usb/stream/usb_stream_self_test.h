/* kernel/drivers/usb/stream/usb_stream_self_test.h — ocarina.self_test=usb-stream: isochronous OUT stream checks on QEMU usb-audio (see docs/drivers/usb.md). */
#pragma once
#include "drivers/usb/usb.h"

extern const usb_class_driver_t usb_stream_self_test_driver;
