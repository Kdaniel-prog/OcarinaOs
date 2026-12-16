/* kernel/drivers/bluetooth/bluetooth.h — Bluetooth adapter API: HCI over USB (see docs/drivers/usb.md). */
#pragma once
#include <stdint.h>

typedef struct {
    char name[64];      /* friendly name from the extended inquiry response, or "Unknown" */
    char address[18];   /* BD_ADDR as "AA:BB:CC:DD:EE:FF" */
    char type[16];      /* from the class of device: "Computer", "Phone", "Headphones", "Speaker", "Keyboard", "Mouse", "Unknown" */
    int  paired;        /* 1 = bonded (pairing is not implemented yet, so always 0) */
    int  rssi;          /* signal strength in dBm, 0 if unknown */
} bt_dev_t;

typedef enum {
    BT_OFF = 0,
    BT_ON,
    BT_SCANNING,
    BT_PAIRING,
} bt_state_t;

/* Looks for PCI Bluetooth controllers; USB HCI adapters register themselves when enumerated. 0 if any adapter exists. */
int bt_init(void);
int bt_has_adapter(void);

/* Classic inquiry for about 5 s; fills up to max devices and returns the count, or -1 without a working adapter. */
int bt_scan(bt_dev_t *out, int max);

int bt_pair(const char *address);     /* not implemented: returns -1 */
int bt_unpair(const char *address);   /* not implemented: returns -1 */
bt_state_t bt_status(void);

struct usb_class_driver;
extern const struct usb_class_driver bluetooth_usb_driver;
