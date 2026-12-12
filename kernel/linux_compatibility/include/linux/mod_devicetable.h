/* linux/mod_devicetable.h — device identification tables drivers match against. */
#pragma once
#include <linux/types.h>

#define PCI_ANY_ID         (~0)
#define VIRTIO_DEV_ANY_ID  0xffffffff

struct pci_device_id {
    __u32 vendor, device;
    __u32 subvendor, subdevice;
    __u32 class, class_mask;
    kernel_ulong_t driver_data;
    __u32 override_only;
};

struct virtio_device_id {
    __u32 device;
    __u32 vendor;
};

struct of_device_id {
    char name[32];
    char type[32];
    char compatible[128];
    const void *data;
};

struct acpi_device_id {
    __u8 id[16];
    kernel_ulong_t driver_data;
    __u32 cls;
    __u32 cls_msk;
};

struct platform_device_id {
    char name[20];
    kernel_ulong_t driver_data;
};
