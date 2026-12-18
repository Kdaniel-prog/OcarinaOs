/* kernel/drivers/wifi/wifi.c — Wi-Fi adapter detection only; drivers come through the Linux driver compatibility layer in phase H7 (see docs/drivers/network.md). */
#include "drivers/network/network_driver.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define PCI_CLASS_NETWORK         0x02
#define PCI_SUBCLASS_OTHER        0x80   /* most Wi-Fi chips report network/other */
#define PCI_VENDOR_QUALCOMM_ATHEROS 0x168C
#define PCI_VENDOR_BROADCOM       0x14E4
#define PCI_VENDOR_MEDIATEK       0x14C3

typedef struct { uint16_t vendor_id; uint16_t device_id; } wifi_device_id_t;

/* Wi-Fi chips that report the wrong PCI class; the class match below catches the rest. */
static const wifi_device_id_t wifi_misreported_class_ids[] = {
    {PCI_VENDOR_INTEL, 0x0082}, {PCI_VENDOR_INTEL, 0x0085}, {PCI_VENDOR_INTEL, 0x008A}, {PCI_VENDOR_INTEL, 0x008B},
    {PCI_VENDOR_INTEL, 0x0090}, {PCI_VENDOR_INTEL, 0x0091}, {PCI_VENDOR_INTEL, 0x08AE}, {PCI_VENDOR_INTEL, 0x08AF},
    {PCI_VENDOR_INTEL, 0x08B1}, {PCI_VENDOR_INTEL, 0x08B2}, {PCI_VENDOR_INTEL, 0x08B3}, {PCI_VENDOR_INTEL, 0x08B4},
    {PCI_VENDOR_INTEL, 0x24F3}, {PCI_VENDOR_INTEL, 0x24F4}, {PCI_VENDOR_INTEL, 0x24FD}, {PCI_VENDOR_INTEL, 0x24FB},
    {PCI_VENDOR_INTEL, 0x2526}, {PCI_VENDOR_INTEL, 0x2723}, {PCI_VENDOR_INTEL, 0x2725}, {PCI_VENDOR_INTEL, 0x7A70},
    {PCI_VENDOR_INTEL, 0xA0F0}, {PCI_VENDOR_INTEL, 0x54F0}, {PCI_VENDOR_INTEL, 0x7E40}, {PCI_VENDOR_INTEL, 0x4DF0},
    {PCI_VENDOR_QUALCOMM_ATHEROS, 0x0032}, {PCI_VENDOR_QUALCOMM_ATHEROS, 0x0033}, {PCI_VENDOR_QUALCOMM_ATHEROS, 0x0034},
    {PCI_VENDOR_QUALCOMM_ATHEROS, 0x003C}, {PCI_VENDOR_QUALCOMM_ATHEROS, 0x0042}, {PCI_VENDOR_QUALCOMM_ATHEROS, 0x0046},
    {PCI_VENDOR_QUALCOMM_ATHEROS, 0x003E},
    {PCI_VENDOR_REALTEK, 0x8821}, {PCI_VENDOR_REALTEK, 0x8822}, {PCI_VENDOR_REALTEK, 0xC821}, {PCI_VENDOR_REALTEK, 0xB822},
    {PCI_VENDOR_REALTEK, 0x8852}, {PCI_VENDOR_REALTEK, 0xA85A},
    {PCI_VENDOR_BROADCOM, 0x4311}, {PCI_VENDOR_BROADCOM, 0x4312}, {PCI_VENDOR_BROADCOM, 0x4315}, {PCI_VENDOR_BROADCOM, 0x432B},
    {PCI_VENDOR_BROADCOM, 0x4353}, {PCI_VENDOR_BROADCOM, 0x4357}, {PCI_VENDOR_BROADCOM, 0x4359}, {PCI_VENDOR_BROADCOM, 0x43A0},
    {PCI_VENDOR_BROADCOM, 0x43BA}, {PCI_VENDOR_BROADCOM, 0x43BC},
    {PCI_VENDOR_MEDIATEK, 0x7961}, {PCI_VENDOR_MEDIATEK, 0x0608}, {PCI_VENDOR_MEDIATEK, 0x7922},
};

static void wifi_report(const pci_device_t *device) {
    serial_puts("[WiFi] adapter detected at PCI ");
    serial_put_decimal(device->bus); serial_puts(":"); serial_put_decimal(device->device); serial_puts(".");
    serial_put_decimal(device->function);
    serial_puts(", no driver until the Linux driver compatibility layer (phase H7)\n");
}

static int wifi_is_misreported_class(const pci_device_t *device) {
    for (size_t index = 0; index < sizeof(wifi_misreported_class_ids) / sizeof(wifi_misreported_class_ids[0]); index++)
        if (wifi_misreported_class_ids[index].vendor_id == device->vendor_id && wifi_misreported_class_ids[index].device_id == device->device_id)
            return 1;
    return 0;
}

void wifi_detect_adapters(void) {
    for (const pci_device_t *device = pci_find_next_by_class(PCI_CLASS_NETWORK, PCI_SUBCLASS_OTHER, NULL); device;
         device = pci_find_next_by_class(PCI_CLASS_NETWORK, PCI_SUBCLASS_OTHER, device))
        wifi_report(device);
    for (int index = 0; index < pci_device_count(); index++) {
        const pci_device_t *device = pci_device_at(index);
        int reported_above = device->class_code == PCI_CLASS_NETWORK && device->subclass == PCI_SUBCLASS_OTHER;
        if (!reported_above && wifi_is_misreported_class(device)) wifi_report(device);
    }
}
