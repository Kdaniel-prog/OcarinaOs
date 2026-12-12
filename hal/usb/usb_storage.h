/* hal/usb/usb_storage.h — USB mass storage (Bulk-Only Transport, SCSI) behind a small sector API (see docs/drivers/usb.md). */
#pragma once
#include "usb.h"

extern const usb_class_driver_t usb_storage_driver;

/* Device indexes run from 0 to USB_STORAGE_MAXIMUM_DEVICES - 1; empty slots return -1. Call only from thread context. */
#define USB_STORAGE_MAXIMUM_DEVICES 4
int usb_storage_geometry(int device_index, uint64_t *sector_count, uint32_t *sector_size);
int usb_storage_read_sectors(int device_index, uint64_t first_sector, uint32_t sector_count, void *buffer);
