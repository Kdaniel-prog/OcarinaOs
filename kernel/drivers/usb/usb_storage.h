/* kernel/drivers/usb/usb_storage.h — USB mass storage (Bulk-Only Transport, SCSI), registered with kernel/block (see docs/drivers/usb.md). */
#pragma once
#include "usb.h"

extern const usb_class_driver_t usb_storage_driver;
