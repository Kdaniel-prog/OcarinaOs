/* kernel/drivers/network/intel/e1000e/e1000e_phy.c — e1000e PHY access over MDIC, copper link setup, link-change handling and PHY recovery (see docs/drivers/network.md). */
#include "e1000e_phy.h"
#include "drivers/network/mii.h"
#include "core/log/log.h"
#include <stddef.h>

#define E1000E_MDIC_REGISTER_SHIFT           16
#define E1000E_MDIC_REGISTER_MASK            (0x1Fu << E1000E_MDIC_REGISTER_SHIFT)
#define E1000E_MDIC_PHY_SHIFT                21
#define E1000E_MDIC_OPERATION_WRITE          (1u << 26)
#define E1000E_MDIC_OPERATION_READ           (1u << 27)
#define E1000E_MDIC_READY                    (1u << 28)
#define E1000E_MDIC_ERROR                    (1u << 30)
#define E1000E_MDIC_TIMEOUT_MICROSECONDS     100000   /* Linux polls 3 x 640 times 50 us */
#define E1000E_MDIC_RETRIES                  2        /* Linux phy->retry_count on PCH */
#define E1000E_MDIC_RETRY_DELAY_MILLISECONDS 10

#define E1000E_PHY_PAGE_SELECT               0x1F
#define E1000E_PHY_PAGE_SHIFT                5
#define E1000E_PHY_NUMBER_MASK               0x1Fu
#define E1000E_PHY_LAST_UNPAGED_NUMBER       0x0F
#define E1000E_PHY_PORT_PAGES_START          768      /* Linux HV_INTC_FC_PAGE_START: these pages answer at address 1 */
#define E1000E_PHY_ADDRESS_DISCRETE          1
#define E1000E_PHY_ADDRESS_CHIPSET           2
#define E1000E_PHY_ADDRESS_PORT_PAGES        1
#define E1000E_PHY_IDENTIFIER_ABSENT         0xFFFF

#define E1000E_SEMAPHORE_FREE_MILLISECONDS   100      /* Linux PHY_CFG_TIMEOUT */
#define E1000E_SEMAPHORE_GRANT_MILLISECONDS  1000     /* Linux SW_FLAG_TIMEOUT */

#define E1000_CTRL_FORCE_SPEED               (1u << 11)
#define E1000_CTRL_FORCE_DUPLEX              (1u << 12)
#define E1000E_PHY_RESET_ASSERT_MICROSECONDS 100
#define E1000E_PHY_RESET_SETTLE_MICROSECONDS 150
#define E1000E_EECD_AUTO_READ_DONE           (1u << 9)
#define E1000E_STATUS_LAN_INIT_DONE          (1u << 9)
#define E1000E_STATUS_PHY_RESET_ASSERTED     (1u << 10)
#define E1000E_CONFIGURATION_TIMEOUT_MICROSECONDS 150000   /* Linux E1000_ICH8_LAN_INIT_TIMEOUT x 100 us */

#define E1000E_LINK_CHECK_MILLISECONDS       2000     /* after a link loss: does the PHY still answer? */
#define E1000E_RECOVERY_ATTEMPTS_MAXIMUM     3

static int e1000e_take_semaphore(e1000_device_t *core) {
    volatile uint8_t *registers = core->registers;
    if (!SLEEP_UNTIL(!(mmio_read32(registers, E1000E_EXTENDED_CONFIG_CONTROL) & E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG),
                     E1000E_SEMAPHORE_FREE_MILLISECONDS)) return 0;
    e1000_write(core, E1000E_EXTENDED_CONFIG_CONTROL, e1000_read(core, E1000E_EXTENDED_CONFIG_CONTROL) | E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG);
    if (SLEEP_UNTIL(mmio_read32(registers, E1000E_EXTENDED_CONFIG_CONTROL) & E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG,
                    E1000E_SEMAPHORE_GRANT_MILLISECONDS)) return 1;
    e1000_write(core, E1000E_EXTENDED_CONFIG_CONTROL, e1000_read(core, E1000E_EXTENDED_CONFIG_CONTROL) & ~E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG);
    return 0;
}

int e1000e_phy_acquire(e1000e_device_t *device) {
    sleep_lock_acquire(&device->phy_lock);
    if (e1000e_take_semaphore(&device->core)) return 0;
    sleep_lock_release(&device->phy_lock);
    network_driver_report_failure("e1000e", "firmware holds the PHY semaphore");
    return -ETIMEDOUT;
}

void e1000e_phy_release(e1000e_device_t *device) {
    e1000_write(&device->core, E1000E_EXTENDED_CONFIG_CONTROL,
                e1000_read(&device->core, E1000E_EXTENDED_CONFIG_CONTROL) & ~E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG);
    sleep_lock_release(&device->phy_lock);
}

/* One MDIC transaction; the MAC echoes the register number, which catches a transaction answered for another one. */
static int e1000e_mdic_transfer(e1000e_device_t *device, uint32_t command, uint16_t *value) {
    uint32_t number = (command & E1000E_MDIC_REGISTER_MASK) >> E1000E_MDIC_REGISTER_SHIFT;
    int retries = device->phy_retry ? E1000E_MDIC_RETRIES : 0;
    for (int attempt = 0; attempt <= retries; attempt++) {
        if (attempt) network_sleep_milliseconds(E1000E_MDIC_RETRY_DELAY_MILLISECONDS);
        e1000_write(&device->core, E1000_MDIC, command);
        if (!network_wait_for_bits(device->core.registers, E1000_MDIC, E1000E_MDIC_READY, E1000E_MDIC_READY, E1000E_MDIC_TIMEOUT_MICROSECONDS))
            continue;
        uint32_t result = e1000_read(&device->core, E1000_MDIC);
        if ((result & E1000E_MDIC_ERROR) || ((result & E1000E_MDIC_REGISTER_MASK) >> E1000E_MDIC_REGISTER_SHIFT) != number) continue;
        if (value) *value = (uint16_t)result;
        return 0;
    }
    return -EIO;
}

static uint32_t e1000e_mdic_command(uint32_t address, uint32_t number, uint32_t operation) {
    return operation | number << E1000E_MDIC_REGISTER_SHIFT | address << E1000E_MDIC_PHY_SHIFT;
}

/* PCH PHYs (Linux __e1000_read_phy_reg_hv): page 0 at address 2, the port pages from 768 at address 1, page select in register 31. */
static int e1000e_phy_access(e1000e_device_t *device, uint32_t phy_register, uint32_t operation, uint16_t *value) {
    uint32_t page = phy_register >> E1000E_PHY_PAGE_SHIFT;
    uint32_t number = phy_register & E1000E_PHY_NUMBER_MASK;
    uint32_t address = E1000E_PHY_ADDRESS_DISCRETE;
    if (!e1000e_is_chipset(device) && page) return -EINVAL;
    if (e1000e_is_chipset(device)) {
        if (page && page < E1000E_PHY_PORT_PAGES_START) return -EINVAL;   /* the debug pages are never used */
        address = page >= E1000E_PHY_PORT_PAGES_START ? E1000E_PHY_ADDRESS_PORT_PAGES : E1000E_PHY_ADDRESS_CHIPSET;
        if (number > E1000E_PHY_LAST_UNPAGED_NUMBER) {
            uint32_t selected_page = page == E1000E_PHY_PORT_PAGES_START ? 0 : page;
            int result = e1000e_mdic_transfer(device, e1000e_mdic_command(E1000E_PHY_ADDRESS_PORT_PAGES, E1000E_PHY_PAGE_SELECT,
                                              E1000E_MDIC_OPERATION_WRITE) | selected_page << E1000E_PHY_PAGE_SHIFT, NULL);
            if (result) return result;
        }
    }
    uint32_t command = e1000e_mdic_command(address, number, operation);
    if (operation == E1000E_MDIC_OPERATION_WRITE) return e1000e_mdic_transfer(device, command | *value, NULL);
    return e1000e_mdic_transfer(device, command, value);
}

int e1000e_phy_read(e1000e_device_t *device, uint32_t phy_register, uint16_t *value) {
    return e1000e_phy_access(device, phy_register, E1000E_MDIC_OPERATION_READ, value);
}

int e1000e_phy_write(e1000e_device_t *device, uint32_t phy_register, uint16_t value) {
    return e1000e_phy_access(device, phy_register, E1000E_MDIC_OPERATION_WRITE, &value);
}

int e1000e_phy_identify(e1000e_device_t *device) {
    uint16_t identifier_high = 0, identifier_low = 0;
    int result = e1000e_phy_read(device, MII_PHYSID1, &identifier_high);
    if (!result) result = e1000e_phy_read(device, MII_PHYSID2, &identifier_low);
    if (result) return result;
    if (identifier_high == E1000E_PHY_IDENTIFIER_ABSENT || identifier_low == E1000E_PHY_IDENTIFIER_ABSENT) return -ENODEV;
    uint32_t identifier = MII_PHY_IDENTIFIER(identifier_high, identifier_low) & MII_PHY_REVISION_MASK;
    if (device->phy_identifier && device->phy_identifier != identifier) return -ENODEV;
    device->phy_identifier = identifier;
    return 0;
}

void e1000e_wait_for_configuration(e1000e_device_t *device) {
    e1000_device_t *core = &device->core;
    if (!e1000e_is_chipset(device)) {
        if (!network_wait_for_bits(core->registers, E1000_EECD, E1000E_EECD_AUTO_READ_DONE, E1000E_EECD_AUTO_READ_DONE,
                                   E1000E_CONFIGURATION_TIMEOUT_MICROSECONDS))
            network_driver_report_failure("e1000e", "NVM auto-read did not complete");
        return;
    }
    if (!network_wait_for_bits(core->registers, E1000_STATUS, E1000E_STATUS_LAN_INIT_DONE, E1000E_STATUS_LAN_INIT_DONE,
                               E1000E_CONFIGURATION_TIMEOUT_MICROSECONDS))
        network_driver_report_failure("e1000e", "LAN init did not complete");
    e1000_write(core, E1000_STATUS, e1000_read(core, E1000_STATUS) & ~(E1000E_STATUS_LAN_INIT_DONE | E1000E_STATUS_PHY_RESET_ASSERTED));
}

int e1000e_phy_reset(e1000e_device_t *device) {
    if (e1000e_is_chipset(device) && e1000e_pch_reset_allowed(device) != 0) return 0;   /* the ME owns the PHY: Linux skips the reset too */
    int result = e1000e_phy_acquire(device);
    if (result) return result;
    uint32_t control = e1000_read(&device->core, E1000_CTRL);
    e1000_write(&device->core, E1000_CTRL, control | E1000_CTRL_PHY_RST);
    poll_delay_microseconds(E1000E_PHY_RESET_ASSERT_MICROSECONDS);
    e1000_write(&device->core, E1000_CTRL, control & ~E1000_CTRL_PHY_RST);
    poll_delay_microseconds(E1000E_PHY_RESET_SETTLE_MICROSECONDS);
    e1000e_phy_release(device);
    e1000e_wait_for_configuration(device);
    return e1000e_is_chipset(device) ? e1000e_pch_after_phy_reset(device) : 0;
}

/* Advertises every speed the MAC supports (no 1000 half duplex) and no pause frames: the MAC does not program flow control. */
static int e1000e_phy_start_autonegotiation(e1000e_device_t *device) {
    uint16_t advertisement = 0, gigabit_control = 0, control = 0;
    int result = e1000e_phy_read(device, MII_ADVERTISE, &advertisement);
    if (!result) result = e1000e_phy_read(device, MII_CTRL1000, &gigabit_control);
    if (!result) result = e1000e_phy_read(device, MII_BMCR, &control);
    if (result) return result;
    advertisement = (uint16_t)((advertisement & ~(ADVERTISE_PAUSE_CAP | ADVERTISE_PAUSE_ASYM)) | ADVERTISE_ALL_10_100);
    gigabit_control = (uint16_t)((gigabit_control & ~ADVERTISE_1000HALF) | ADVERTISE_1000FULL);
    result = e1000e_phy_write(device, MII_ADVERTISE, advertisement);
    if (!result) result = e1000e_phy_write(device, MII_CTRL1000, gigabit_control);
    if (!result) result = e1000e_phy_write(device, MII_BMCR, (uint16_t)(control | BMCR_ANENABLE | BMCR_ANRESTART));
    return result;
}

int e1000e_phy_setup_link(e1000e_device_t *device) {
    uint32_t control = e1000_read(&device->core, E1000_CTRL);
    control |= E1000_CTRL_SLU;
    control &= ~(E1000_CTRL_FORCE_SPEED | E1000_CTRL_FORCE_DUPLEX | E1000_CTRL_LRST | E1000_CTRL_ILOS | E1000_CTRL_PHY_RST);
    e1000_write(&device->core, E1000_CTRL, control);
    if (e1000e_is_chipset(device) && e1000e_pch_reset_allowed(device) != 0) return 0;   /* the ME configured the PHY */
    int result = e1000e_phy_acquire(device);
    if (result) return result;
    result = e1000e_phy_identify(device);
    if (!result && e1000e_is_chipset(device)) result = e1000e_pch_setup_copper(device);
    if (!result) result = e1000e_phy_start_autonegotiation(device);
    e1000e_phy_release(device);
    return result;
}

/* The link bit latches low, so the second read is the current state. */
static int e1000e_phy_read_link(e1000e_device_t *device, int *link_up) {
    uint16_t status = 0;
    int result = e1000e_phy_read(device, MII_BMSR, &status);
    if (!result) result = e1000e_phy_read(device, MII_BMSR, &status);
    *link_up = (status & BMSR_LSTATUS) != 0;
    return result;
}

static void e1000e_report_link(e1000e_device_t *device) {
    const pci_device_t *pci_device = device->core.pci_device;
    if (!device->link_up) {
        log_write(LOG_INFO, "[e1000e] %04x:%04x PHY %08x link down", pci_device->vendor_id, pci_device->device_id, device->phy_identifier);
        return;
    }
    uint32_t status = e1000_read(&device->core, E1000_STATUS);
    log_write(LOG_INFO, "[e1000e] %04x:%04x PHY %08x link up, %u Mbit/s %s duplex", pci_device->vendor_id, pci_device->device_id,
              device->phy_identifier, e1000_link_speed_megabits(status), (status & E1000_STATUS_FD) ? "full" : "half");
}

static int e1000e_phy_answers(e1000e_device_t *device) {
    if (e1000e_phy_acquire(device)) return 0;
    int result = e1000e_phy_identify(device);
    e1000e_phy_release(device);
    return result == 0;
}

/* Bounded: each attempt power-cycles (PCH) or resets the PHY, and the wait before the next check doubles. */
static void e1000e_recover_phy(e1000e_device_t *device) {
    const pci_device_t *pci_device = device->core.pci_device;
    if (device->recovery_attempts > E1000E_RECOVERY_ATTEMPTS_MAXIMUM) return;
    if (device->recovery_attempts++ == E1000E_RECOVERY_ATTEMPTS_MAXIMUM) {
        log_write(LOG_WARNING, "[e1000e] %04x:%04x PHY still does not answer, giving up until resume", pci_device->vendor_id, pci_device->device_id);
        return;
    }
    log_write(LOG_WARNING, "[e1000e] %04x:%04x PHY does not answer, re-initializing it (attempt %u of %u)", pci_device->vendor_id,
              pci_device->device_id, device->recovery_attempts, E1000E_RECOVERY_ATTEMPTS_MAXIMUM);
    int result = e1000e_is_chipset(device) ? e1000e_pch_prepare_phy(device) : 0;
    if (!result) result = e1000e_phy_reset(device);
    if (!result) result = e1000e_phy_setup_link(device);
    network_timer_arm_in(&device->link_check_timer, (uint64_t)E1000E_LINK_CHECK_MILLISECONDS << device->recovery_attempts);
}

static void e1000e_link_check_expired(network_timer_t *timer) {
    e1000e_device_t *device = (e1000e_device_t *)((uint8_t *)timer - offsetof(e1000e_device_t, link_check_timer));
    if (device->stopped) return;
    if (e1000e_phy_answers(device)) return;   /* only the cable is out: the next link-change interrupt brings the link back */
    e1000e_recover_phy(device);
}

/* Network thread, after a link-change interrupt (Linux e1000_check_for_copper_link_ich8lan). */
static void e1000e_link_event(e1000_device_t *core) {
    e1000e_device_t *device = (e1000e_device_t *)core;
    if (device->stopped) return;
    int link_up = 0;
    int result = e1000e_phy_acquire(device);
    if (!result) {
        result = e1000e_phy_read_link(device, &link_up);
        if (!result && e1000e_is_chipset(device)) result = e1000e_pch_link_changed(device, link_up);
        e1000e_phy_release(device);
    }
    if (result) {
        network_timer_arm_in(&device->link_check_timer, 0);
        return;
    }
    if (link_up != device->link_up) {
        device->link_up = (uint8_t)link_up;
        e1000e_report_link(device);
    }
    if (link_up) {
        device->recovery_attempts = 0;
        network_timer_cancel(&device->link_check_timer);
    } else {
        network_timer_arm_in(&device->link_check_timer, E1000E_LINK_CHECK_MILLISECONDS);
    }
}

void e1000e_phy_attach(e1000e_device_t *device) {
    device->phy_lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    device->phy_retry = 1;
    network_timer_initialize(&device->link_check_timer, e1000e_link_check_expired);
    device->core.link_event = e1000e_link_event;
}
