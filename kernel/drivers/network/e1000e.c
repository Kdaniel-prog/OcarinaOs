/* kernel/drivers/network/e1000e.c — Intel 82574L/82583V and PCH-integrated I217/I218/I219 on the shared e1000 core (see docs/drivers/network.md). */
#include "e1000.h"
#include "../../mm/heap.h"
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
#define E1000E_DISCRETE(device_id) PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_INTEL, device_id, 0)
#define E1000E_CHIPSET(device_id)  PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_INTEL, device_id, 1)
static const pci_device_id_t e1000e_identifiers[] = {
    E1000E_DISCRETE(0x10D3),   /* 82574L (QEMU -device e1000e) */
    E1000E_DISCRETE(0x10F6),   /* 82574LA */
    E1000E_DISCRETE(0x150C),   /* 82583V */
    /* MACs integrated into the chipset (PCH) with an external I217/I218/I219 PHY; IDs from Linux e1000e hw.h. */
    /* I217-LM/V, Lynx Point */
    E1000E_CHIPSET(0x153A), E1000E_CHIPSET(0x153B),
    /* I218, Lynx Point LP / Wildcat Point */
    E1000E_CHIPSET(0x155A), E1000E_CHIPSET(0x1559), E1000E_CHIPSET(0x15A0), E1000E_CHIPSET(0x15A1), E1000E_CHIPSET(0x15A2), E1000E_CHIPSET(0x15A3),
    /* I219 LM/V 1-3, Sunrise Point / Lewisburg */
    E1000E_CHIPSET(0x156F), E1000E_CHIPSET(0x1570), E1000E_CHIPSET(0x15B7), E1000E_CHIPSET(0x15B8), E1000E_CHIPSET(0x15B9),
    /* I219 LM/V 4-5, Sunrise Point */
    E1000E_CHIPSET(0x15D7), E1000E_CHIPSET(0x15D8), E1000E_CHIPSET(0x15E3), E1000E_CHIPSET(0x15D6),
    /* I219 LM/V 6-7, Cannon Point */
    E1000E_CHIPSET(0x15BD), E1000E_CHIPSET(0x15BE), E1000E_CHIPSET(0x15BB), E1000E_CHIPSET(0x15BC),
    /* I219 LM/V 8-9, Ice Point */
    E1000E_CHIPSET(0x15DF), E1000E_CHIPSET(0x15E0), E1000E_CHIPSET(0x15E1), E1000E_CHIPSET(0x15E2),
    /* I219 LM/V 10-12, Comet Point */
    E1000E_CHIPSET(0x0D4E), E1000E_CHIPSET(0x0D4F), E1000E_CHIPSET(0x0D4C), E1000E_CHIPSET(0x0D4D), E1000E_CHIPSET(0x0D53), E1000E_CHIPSET(0x0D55),
    /* I219 LM/V 13-15, Tiger Point */
    E1000E_CHIPSET(0x15FB), E1000E_CHIPSET(0x15FC), E1000E_CHIPSET(0x15F9), E1000E_CHIPSET(0x15FA), E1000E_CHIPSET(0x15F4), E1000E_CHIPSET(0x15F5),
    /* I219 LM/V 16-17, Alder Point */
    E1000E_CHIPSET(0x1A1E), E1000E_CHIPSET(0x1A1F), E1000E_CHIPSET(0x1A1C), E1000E_CHIPSET(0x1A1D),
    /* I219 LM/V 22-23, Raptor Point */
    E1000E_CHIPSET(0x0DC7), E1000E_CHIPSET(0x0DC8), E1000E_CHIPSET(0x0DC5), E1000E_CHIPSET(0x0DC6),
    /* I219 LM/V 18-19, Meteor Point / Alder Point */
    E1000E_CHIPSET(0x550A), E1000E_CHIPSET(0x550B), E1000E_CHIPSET(0x550C), E1000E_CHIPSET(0x550D),
    /* I219 LM/V 20-21, Lunar Point */
    E1000E_CHIPSET(0x550E), E1000E_CHIPSET(0x550F), E1000E_CHIPSET(0x5510), E1000E_CHIPSET(0x5511),
    /* I219 LM/V 24, Arrow Lake */
    E1000E_CHIPSET(0x57A0), E1000E_CHIPSET(0x57A1),
    PCI_TABLE_END,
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

/* Reset, tell the firmware the driver owns the NIC, and bring the link up. */
static int e1000e_bring_up(e1000_device_t *device, int chipset_integrated) {
    if (!e1000e_reset(device, chipset_integrated)) return 0;
    e1000_write(device, E1000_CTRL_EXT, e1000_read(device, E1000_CTRL_EXT) | E1000E_CTRL_EXT_DRIVER_LOADED);
    e1000_set_link_up(device);
    return 1;
}

static int e1000e_probe(device_t *device) {
    const pci_device_t *pci_device = pci_device_of(device);
    e1000_device_t *state = kmalloc(sizeof(e1000_device_t));
    if (!state) { network_driver_report_failure("e1000e", "out of memory"); return -ENOMEM; }
    state->pci_device = pci_device;
    state->registers = network_map_registers(pci_device);
    if (!state->registers) { network_driver_report_failure("e1000e", "no register BAR"); kfree(state); return -ENODEV; }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!e1000e_bring_up(state, (int)pci_match_of(device)->driver_data)) { kfree(state); return -ETIMEDOUT; }
    if (!e1000_start(state, "e1000e")) { kfree(state); return -EIO; }
    device->driver_data = state;
    return 0;
}

static int e1000e_suspend(device_t *device) {
    e1000_quiesce(device->driver_data);
    return 0;
}

static int e1000e_resume(device_t *device) {
    if (!e1000e_bring_up(device->driver_data, (int)pci_match_of(device)->driver_data)) return -ETIMEDOUT;
    e1000_restore(device->driver_data);
    return 0;
}

static void e1000e_shutdown(device_t *device) { e1000_quiesce(device->driver_data); }

static const device_power_operations_t e1000e_power = { .suspend = e1000e_suspend, .resume = e1000e_resume };

static device_driver_t e1000e_driver = {
    .name = "e1000e", .bus = &pci_bus_type, .identifiers = e1000e_identifiers, .probe = e1000e_probe, .shutdown = e1000e_shutdown, .power = &e1000e_power,
};

void e1000e_driver_register(void) { driver_register(&e1000e_driver); }
