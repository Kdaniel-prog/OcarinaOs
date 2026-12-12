/* hal/net/e1000e.c — Intel 82574L/82583V and PCH-integrated I217/I218/I219 on the shared e1000 core (see docs/drivers/network.md). */
#include "e1000.h"
#include "../../kernel/mm/heap.h"
#include <stddef.h>

#define E1000E_EXTENDED_CONFIG_CONTROL  0x0F00
#define E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG (1u << 5)
#define E1000E_EECD_AUTO_READ_DONE      (1u << 9)
#define E1000E_STATUS_LAN_INIT_DONE     (1u << 9)
#define E1000E_CTRL_EXT_DRIVER_LOADED   (1u << 28)

#define E1000E_QUIESCE_MICROSECONDS             10000
#define E1000E_MASTER_DISABLE_TIMEOUT_MICROSECONDS 10000
#define E1000E_SOFTWARE_FLAG_TIMEOUT_MICROSECONDS  100000
#define E1000E_RESET_SETTLE_MICROSECONDS        20000
#define E1000E_CONFIGURATION_TIMEOUT_MICROSECONDS 50000

/* Discrete PCIe controllers: the PHY is on the same chip and an EEPROM/flash holds the MAC address. */
static const uint16_t e1000e_discrete_device_ids[] = {
    0x10D3,   /* 82574L (QEMU -device e1000e) */
    0x10F6,   /* 82574LA */
    0x150C,   /* 82583V */
};

/* MACs integrated into the chipset (PCH) with an external I217/I218/I219 PHY; IDs from Linux e1000e hw.h. */
static const uint16_t e1000e_chipset_device_ids[] = {
    0x153A, 0x153B,                                   /* I217-LM/V, Lynx Point */
    0x155A, 0x1559, 0x15A0, 0x15A1, 0x15A2, 0x15A3,   /* I218, Lynx Point LP / Wildcat Point */
    0x156F, 0x1570, 0x15B7, 0x15B8, 0x15B9,           /* I219 LM/V 1-3, Sunrise Point / Lewisburg */
    0x15D7, 0x15D8, 0x15E3, 0x15D6,                   /* I219 LM/V 4-5, Sunrise Point */
    0x15BD, 0x15BE, 0x15BB, 0x15BC,                   /* I219 LM/V 6-7, Cannon Point */
    0x15DF, 0x15E0, 0x15E1, 0x15E2,                   /* I219 LM/V 8-9, Ice Point */
    0x0D4E, 0x0D4F, 0x0D4C, 0x0D4D, 0x0D53, 0x0D55,   /* I219 LM/V 10-12, Comet Point */
    0x15FB, 0x15FC, 0x15F9, 0x15FA, 0x15F4, 0x15F5,   /* I219 LM/V 13-15, Tiger Point */
    0x1A1E, 0x1A1F, 0x1A1C, 0x1A1D,                   /* I219 LM/V 16-17, Alder Point */
    0x0DC7, 0x0DC8, 0x0DC5, 0x0DC6,                   /* I219 LM/V 22-23, Raptor Point */
    0x550A, 0x550B, 0x550C, 0x550D,                   /* I219 LM/V 18-19, Meteor Point / Alder Point */
    0x550E, 0x550F, 0x5510, 0x5511,                   /* I219 LM/V 20-21, Lunar Point */
    0x57A0, 0x57A1,                                   /* I219 LM/V 24, Arrow Lake */
};

/* The chipset's management engine shares the MAC and PHY; this semaphore keeps it out while we reset. */
static int e1000e_acquire_software_flag(e1000_device_t *device) {
    e1000_write(device, E1000E_EXTENDED_CONFIG_CONTROL, e1000_read(device, E1000E_EXTENDED_CONFIG_CONTROL) | E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG);
    return network_wait_for_bits(device->registers, E1000E_EXTENDED_CONFIG_CONTROL, E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG,
                                 E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG, E1000E_SOFTWARE_FLAG_TIMEOUT_MICROSECONDS);
}

static void e1000e_release_software_flag(e1000_device_t *device) {
    e1000_write(device, E1000E_EXTENDED_CONFIG_CONTROL, e1000_read(device, E1000E_EXTENDED_CONFIG_CONTROL) & ~E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG);
}

/* Waits until the NVM has reloaded the MAC address and configuration; a timeout is reported but not fatal. */
static void e1000e_wait_for_configuration(e1000_device_t *device, int chipset_integrated) {
    if (chipset_integrated) {
        if (!network_wait_for_bits(device->registers, E1000_STATUS, E1000E_STATUS_LAN_INIT_DONE, E1000E_STATUS_LAN_INIT_DONE,
                                   E1000E_CONFIGURATION_TIMEOUT_MICROSECONDS))
            network_driver_report_failure("e1000e", "LAN init did not complete");
        e1000_write(device, E1000_STATUS, e1000_read(device, E1000_STATUS) & ~E1000E_STATUS_LAN_INIT_DONE);
    } else if (!network_wait_for_bits(device->registers, E1000_EECD, E1000E_EECD_AUTO_READ_DONE, E1000E_EECD_AUTO_READ_DONE,
                                      E1000E_CONFIGURATION_TIMEOUT_MICROSECONDS)) {
        network_driver_report_failure("e1000e", "NVM auto-read did not complete");
    }
}

static int e1000e_reset(e1000_device_t *device, int chipset_integrated) {
    e1000_disable_interrupts(device);
    e1000_write(device, E1000_RCTL, 0);
    e1000_write(device, E1000_TCTL, E1000_TCTL_PSP);
    poll_delay_microseconds(E1000E_QUIESCE_MICROSECONDS);

    e1000_write(device, E1000_CTRL, e1000_read(device, E1000_CTRL) | E1000_CTRL_GIO_MASTER_DISABLE);
    if (!network_wait_for_bits(device->registers, E1000_STATUS, E1000_STATUS_GIO_MASTER_ENABLE, 0, E1000E_MASTER_DISABLE_TIMEOUT_MICROSECONDS))
        network_driver_report_failure("e1000e", "bus master did not stop");

    if (chipset_integrated && !e1000e_acquire_software_flag(device)) {
        network_driver_report_failure("e1000e", "management engine holds the software flag");
        return 0;
    }
    e1000_write(device, E1000_CTRL, e1000_read(device, E1000_CTRL) | E1000_CTRL_RST);
    poll_delay_microseconds(E1000E_RESET_SETTLE_MICROSECONDS);
    int reset_done = network_wait_for_bits(device->registers, E1000_CTRL, E1000_CTRL_RST, 0, E1000_RESET_TIMEOUT_MICROSECONDS);
    if (chipset_integrated) e1000e_release_software_flag(device);
    if (!reset_done) { network_driver_report_failure("e1000e", "reset timed out"); return 0; }

    e1000e_wait_for_configuration(device, chipset_integrated);
    e1000_disable_interrupts(device);
    return 1;
}

static void e1000e_attach(const pci_device_t *pci_device, int chipset_integrated) {
    e1000_device_t *device = kmalloc(sizeof(e1000_device_t));
    if (!device) { network_driver_report_failure("e1000e", "out of memory"); return; }
    device->pci_device = pci_device;
    device->registers = network_map_registers(pci_device);
    if (!device->registers) { network_driver_report_failure("e1000e", "no register BAR"); kfree(device); return; }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!e1000e_reset(device, chipset_integrated)) { kfree(device); return; }
    e1000_write(device, E1000_CTRL_EXT, e1000_read(device, E1000_CTRL_EXT) | E1000E_CTRL_EXT_DRIVER_LOADED);
    e1000_set_link_up(device);
    if (!e1000_start(device, "e1000e")) kfree(device);
}

static void e1000e_attach_discrete(const pci_device_t *pci_device) { e1000e_attach(pci_device, 0); }
static void e1000e_attach_chipset(const pci_device_t *pci_device)  { e1000e_attach(pci_device, 1); }

void e1000e_probe(void) {
    network_probe_devices(PCI_VENDOR_INTEL, e1000e_discrete_device_ids,
                          sizeof(e1000e_discrete_device_ids) / sizeof(e1000e_discrete_device_ids[0]), e1000e_attach_discrete);
    network_probe_devices(PCI_VENDOR_INTEL, e1000e_chipset_device_ids,
                          sizeof(e1000e_chipset_device_ids) / sizeof(e1000e_chipset_device_ids[0]), e1000e_attach_chipset);
}
