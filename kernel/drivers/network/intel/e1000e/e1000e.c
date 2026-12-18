/* kernel/drivers/network/intel/e1000e/e1000e.c — Intel 82574L/82583V and PCH-integrated I217/I218/I219 on the shared e1000 core (see docs/drivers/network.md). */
#include "e1000e_phy.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include <stddef.h>

#define E1000E_CTRL_EXT_DRIVER_LOADED   (1u << 28)

#define E1000E_QUIESCE_MICROSECONDS             10000
#define E1000E_MASTER_DISABLE_TIMEOUT_MICROSECONDS 10000
#define E1000E_RESET_SETTLE_MICROSECONDS        20000

/* Device IDs and families from Linux e1000e hw.h and its board_* table. */
#define E1000E_ENTRY(device_id, generation) PCI_DEVICE_ENTRY_DATA(PCI_VENDOR_INTEL, device_id, generation)
static const pci_device_id_t e1000e_identifiers[] = {
    E1000E_ENTRY(0x10D3, E1000E_DISCRETE),   /* 82574L (QEMU -device e1000e) */
    E1000E_ENTRY(0x10F6, E1000E_DISCRETE),   /* 82574LA */
    E1000E_ENTRY(0x150C, E1000E_DISCRETE),   /* 82583V */
    /* I217-LM/V; I218 LM/V, LM2/V2, LM3/V3 */
    E1000E_ENTRY(0x153A, E1000E_PCH_LYNX_POINT), E1000E_ENTRY(0x153B, E1000E_PCH_LYNX_POINT),
    E1000E_ENTRY(0x155A, E1000E_PCH_LYNX_POINT), E1000E_ENTRY(0x1559, E1000E_PCH_LYNX_POINT),
    E1000E_ENTRY(0x15A0, E1000E_PCH_LYNX_POINT), E1000E_ENTRY(0x15A1, E1000E_PCH_LYNX_POINT),
    E1000E_ENTRY(0x15A2, E1000E_PCH_LYNX_POINT), E1000E_ENTRY(0x15A3, E1000E_PCH_LYNX_POINT),
    /* I219 LM/V 1-5 (Sunrise Point, Lewisburg) and 12 (Comet Point) */
    E1000E_ENTRY(0x156F, E1000E_PCH_SUNRISE_POINT), E1000E_ENTRY(0x1570, E1000E_PCH_SUNRISE_POINT),
    E1000E_ENTRY(0x15B7, E1000E_PCH_SUNRISE_POINT), E1000E_ENTRY(0x15B8, E1000E_PCH_SUNRISE_POINT),
    E1000E_ENTRY(0x15B9, E1000E_PCH_SUNRISE_POINT), E1000E_ENTRY(0x15D7, E1000E_PCH_SUNRISE_POINT),
    E1000E_ENTRY(0x15D8, E1000E_PCH_SUNRISE_POINT), E1000E_ENTRY(0x15E3, E1000E_PCH_SUNRISE_POINT),
    E1000E_ENTRY(0x15D6, E1000E_PCH_SUNRISE_POINT), E1000E_ENTRY(0x0D53, E1000E_PCH_SUNRISE_POINT),
    E1000E_ENTRY(0x0D55, E1000E_PCH_SUNRISE_POINT),
    /* I219 LM/V 6-7 (Cannon Point), 8-9 (Ice Point), 10-11 (Comet Point) */
    E1000E_ENTRY(0x15BD, E1000E_PCH_CANNON_POINT), E1000E_ENTRY(0x15BE, E1000E_PCH_CANNON_POINT),
    E1000E_ENTRY(0x15BB, E1000E_PCH_CANNON_POINT), E1000E_ENTRY(0x15BC, E1000E_PCH_CANNON_POINT),
    E1000E_ENTRY(0x15DF, E1000E_PCH_CANNON_POINT), E1000E_ENTRY(0x15E0, E1000E_PCH_CANNON_POINT),
    E1000E_ENTRY(0x15E1, E1000E_PCH_CANNON_POINT), E1000E_ENTRY(0x15E2, E1000E_PCH_CANNON_POINT),
    E1000E_ENTRY(0x0D4E, E1000E_PCH_CANNON_POINT), E1000E_ENTRY(0x0D4F, E1000E_PCH_CANNON_POINT),
    E1000E_ENTRY(0x0D4C, E1000E_PCH_CANNON_POINT), E1000E_ENTRY(0x0D4D, E1000E_PCH_CANNON_POINT),
    /* I219 LM/V 13-15 (Tiger Point) */
    E1000E_ENTRY(0x15FB, E1000E_PCH_TIGER_POINT), E1000E_ENTRY(0x15FC, E1000E_PCH_TIGER_POINT),
    E1000E_ENTRY(0x15F9, E1000E_PCH_TIGER_POINT), E1000E_ENTRY(0x15FA, E1000E_PCH_TIGER_POINT),
    E1000E_ENTRY(0x15F4, E1000E_PCH_TIGER_POINT), E1000E_ENTRY(0x15F5, E1000E_PCH_TIGER_POINT),
    /* I219 LM/V 16-17, 19 (Alder Point), 22-23 (Raptor Point) */
    E1000E_ENTRY(0x1A1E, E1000E_PCH_ALDER_POINT), E1000E_ENTRY(0x1A1F, E1000E_PCH_ALDER_POINT),
    E1000E_ENTRY(0x1A1C, E1000E_PCH_ALDER_POINT), E1000E_ENTRY(0x1A1D, E1000E_PCH_ALDER_POINT),
    E1000E_ENTRY(0x550C, E1000E_PCH_ALDER_POINT), E1000E_ENTRY(0x550D, E1000E_PCH_ALDER_POINT),
    E1000E_ENTRY(0x0DC7, E1000E_PCH_ALDER_POINT), E1000E_ENTRY(0x0DC8, E1000E_PCH_ALDER_POINT),
    E1000E_ENTRY(0x0DC5, E1000E_PCH_ALDER_POINT), E1000E_ENTRY(0x0DC6, E1000E_PCH_ALDER_POINT),
    /* I219 LM/V 18 (Meteor Point), 20-21 (Lunar Point), 24 (Arrow Lake), 25-27 (Panther Point), 29 (Nova Lake) */
    E1000E_ENTRY(0x550A, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x550B, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x550E, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x550F, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x5510, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x5511, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x57A0, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x57A1, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x57B3, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x57B4, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x57B5, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x57B6, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x57B7, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x57B8, E1000E_PCH_METEOR_POINT),
    E1000E_ENTRY(0x57B9, E1000E_PCH_METEOR_POINT), E1000E_ENTRY(0x57BA, E1000E_PCH_METEOR_POINT),
    PCI_TABLE_END,
};

/* PCH parts reset MAC and PHY together unless the management engine blocks the PHY reset (Linux e1000_reset_hw_ich8lan). */
static int e1000e_reset(e1000e_device_t *device) {
    e1000_device_t *core = &device->core;
    if (e1000e_is_chipset(device)) e1000e_pch_flush_descriptor_rings(device);
    e1000_disable_interrupts(core);
    e1000_write(core, E1000_RCTL, 0);
    e1000_write(core, E1000_TCTL, E1000_TCTL_PSP);
    poll_delay_microseconds(E1000E_QUIESCE_MICROSECONDS);

    e1000_write(core, E1000_CTRL, e1000_read(core, E1000_CTRL) | E1000_CTRL_GIO_MASTER_DISABLE);
    if (!network_wait_for_bits(core->registers, E1000_STATUS, E1000_STATUS_GIO_MASTER_ENABLE, 0, E1000E_MASTER_DISABLE_TIMEOUT_MICROSECONDS))
        network_driver_report_failure("e1000e", "bus master did not stop");

    uint32_t reset = E1000_CTRL_RST;
    if (e1000e_is_chipset(device)) {
        if (e1000e_pch_reset_allowed(device) == 0) reset |= E1000_CTRL_PHY_RST;
        if (e1000e_phy_acquire(device)) return 0;   /* the hardware reset releases the semaphore itself */
    }
    e1000_write(core, E1000_CTRL, e1000_read(core, E1000_CTRL) | reset);
    poll_delay_microseconds(E1000E_RESET_SETTLE_MICROSECONDS);
    int reset_done = network_wait_for_bits(core->registers, E1000_CTRL, E1000_CTRL_RST, 0, E1000_RESET_TIMEOUT_MICROSECONDS);
    if (e1000e_is_chipset(device)) e1000e_phy_release(device);
    if (!reset_done) { network_driver_report_failure("e1000e", "reset timed out"); return 0; }

    e1000e_wait_for_configuration(device);
    e1000_disable_interrupts(core);
    if (!(reset & E1000_CTRL_PHY_RST)) return 1;
    return e1000e_pch_after_phy_reset(device) == 0;
}

/* Reset, tell the firmware the driver owns the NIC, set up the PHY and start autonegotiation. */
static int e1000e_bring_up(e1000e_device_t *device) {
    if (e1000e_is_chipset(device) && e1000e_pch_prepare_phy(device)) {
        network_driver_report_failure("e1000e", "PHY workarounds failed");
        return 0;
    }
    if (!e1000e_reset(device)) return 0;
    e1000_write(&device->core, E1000_CTRL_EXT, e1000_read(&device->core, E1000_CTRL_EXT) | E1000E_CTRL_EXT_DRIVER_LOADED);
    if (e1000e_is_chipset(device)) e1000e_pch_configure_mac(device);
    if (e1000e_phy_setup_link(device)) {
        network_driver_report_failure("e1000e", "PHY does not answer");
        return 0;
    }
    return 1;
}

static int e1000e_probe(device_t *device) {
    const pci_device_t *pci_device = pci_device_of(device);
    e1000e_device_t *state = kmalloc(sizeof(e1000e_device_t));
    if (!state) { network_driver_report_failure("e1000e", "out of memory"); return -ENOMEM; }
    memory_set(state, 0, sizeof(*state));
    state->core.pci_device = pci_device;
    state->generation = (e1000e_generation_t)pci_match_of(device)->driver_data;
    state->core.registers = network_map_registers(pci_device);
    if (!state->core.registers) { network_driver_report_failure("e1000e", "no register BAR"); kfree(state); return -ENODEV; }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    e1000e_phy_attach(state);
    if (!e1000e_bring_up(state)) { kfree(state); return -ETIMEDOUT; }
    if (!e1000_start(&state->core, "e1000e")) { kfree(state); return -EIO; }
    if (e1000e_is_chipset(state)) e1000e_pch_configure_mac(state);   /* again: the INTx clock errata depend on the interrupt mode */
    device->driver_data = state;
    e1000_request_link_event(&state->core);
    return 0;
}

/* Waits for a link handler in the network thread to leave the PHY, then keeps it and the timer away until resume. */
static void e1000e_stop(e1000e_device_t *device) {
    sleep_lock_acquire(&device->phy_lock);
    device->stopped = 1;
    sleep_lock_release(&device->phy_lock);
    if (e1000e_is_chipset(device)) e1000e_pch_flush_descriptor_rings(device);
    e1000_quiesce(&device->core);
}

static int e1000e_suspend(device_t *device) {
    e1000e_stop(device->driver_data);
    return 0;
}

static int e1000e_resume(device_t *device) {
    e1000e_device_t *state = device->driver_data;
    state->recovery_attempts = 0;
    state->link_up = 0;
    if (!e1000e_bring_up(state)) return -ETIMEDOUT;
    e1000_restore(&state->core);
    if (e1000e_is_chipset(state)) e1000e_pch_configure_mac(state);
    state->stopped = 0;
    e1000_request_link_event(&state->core);
    return 0;
}

static void e1000e_shutdown(device_t *device) { e1000e_stop(device->driver_data); }

static const device_power_operations_t e1000e_power = { .suspend = e1000e_suspend, .resume = e1000e_resume };

static device_driver_t e1000e_driver = {
    .name = "e1000e", .bus = &pci_bus_type, .identifiers = e1000e_identifiers, .probe = e1000e_probe, .shutdown = e1000e_shutdown, .power = &e1000e_power,
};

void e1000e_driver_register(void) { driver_register(&e1000e_driver); }
