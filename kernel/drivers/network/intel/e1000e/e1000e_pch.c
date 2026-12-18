/* kernel/drivers/network/intel/e1000e/e1000e_pch.c — chipset (PCH) e1000e parts: ULP exit, SMBus/PCIe PHY interconnect, LANPHYPC power cycle, errata (see docs/drivers/network.md). */
#include "e1000e_phy.h"
#include "core/log/log.h"

/* MAC registers of the PCH parts (Linux e1000e regs.h and ich8lan.h). */
#define E1000E_FEXTNVM6                     0x0010
#define E1000E_FEXTNVM4                     0x0024
#define E1000E_FEXTNVM                      0x0028
#define E1000E_FEXTNVM3                     0x003C
#define E1000E_FEXTNVM7                     0x00E4
#define E1000E_PHY_CONTROL                  0x0F10
#define E1000E_PCIE_ANALOG_CONFIG           0x0F18
#define E1000E_IOSF_PORT_CONFIG             0x0F28
#define E1000E_PACKET_BUFFER_ECC_STATUS     0x100C
#define E1000E_KUMERAN_BAND_GAP             0x3004
#define E1000E_TRANSMIT_DESCRIPTOR_CONTROL_0 0x3828
#define E1000E_TRANSMIT_DESCRIPTOR_CONTROL_1 0x3928
#define E1000E_TRANSMIT_ARBITRATION_0       0x3840
#define E1000E_TRANSMIT_ARBITRATION_1       0x3940
#define E1000E_RECEIVE_FILTER_CONTROL       0x5008
#define E1000E_HOST_TO_ME                   0x5B50
#define E1000E_FEXTNVM9                     0x5BB4
#define E1000E_FEXTNVM11                    0x5BBC
#define E1000E_FEXTNVM12                    0x5BC0
#define E1000E_FILTER_DEBUG                 0x5F04

#define E1000E_CTRL_LANPHYPC_OVERRIDE       (1u << 16)
#define E1000E_CTRL_LANPHYPC_VALUE          (1u << 17)
#define E1000E_CTRL_MEMORY_ERROR_HANDLING   (1u << 19)
#define E1000E_CTRL_EXT_LANPHYPC_DONE       (1u << 2)
#define E1000E_CTRL_EXT_FORCE_SMBUS         (1u << 11)
#define E1000E_CTRL_EXT_RELAXED_ORDERING_OFF (1u << 17)
#define E1000E_CTRL_EXT_PHY_POWER_DOWN      (1u << 20)
#define E1000E_CTRL_EXT_REQUIRED_BIT_22     (1u << 22)
#define E1000E_EXTENDED_CONFIG_GATE_PHY     (1u << 7)
#define E1000E_FIRMWARE_ULP_CONFIG_DONE     (1u << 10)
#define E1000E_HOST_TO_ME_ULP               (1u << 11)
#define E1000E_HOST_TO_ME_ENFORCE_SETTINGS  (1u << 12)
#define E1000E_FEXTNVM_SOFTWARE_CONFIG      (1u << 27)
#define E1000E_FEXTNVM3_PHY_CONFIG_COUNTER_MASK  0x0C000000u
#define E1000E_FEXTNVM3_PHY_CONFIG_COUNTER_50MS  0x08000000u
#define E1000E_FEXTNVM4_BEACON_DURATION_MASK 0x7u
#define E1000E_FEXTNVM4_BEACON_DURATION_8US 0x7u
#define E1000E_FEXTNVM6_K1_OFF_ENABLE       (1u << 31)
#define E1000E_FEXTNVM7_SIDE_CLOCK_UNGATE   (1u << 2)
#define E1000E_FEXTNVM7_DISABLE_SMBUS_PERST (1u << 5)
#define E1000E_FEXTNVM9_IOSF_CLOCK_GATE_OFF (1u << 11)
#define E1000E_FEXTNVM9_IOSF_CLOCK_REQUEST_OFF (1u << 12)
#define E1000E_FEXTNVM11_DISABLE_MULR_FIX   (1u << 13)
#define E1000E_FEXTNVM12_PHY_POWER_DOWN_MASK 0x00C00000u
#define E1000E_FEXTNVM12_PHY_POWER_DOWN_P1  0x00800000u
#define E1000E_PHY_CONTROL_D0_LOW_POWER_LINK (1u << 1)
#define E1000E_PHY_CONTROL_GIGABIT_DISABLE  (1u << 6)
#define E1000E_IOSF_RECEIVE_THRESHOLD_HEX   (1u << 16)
#define E1000E_ECC_ENABLE                   (1u << 16)
#define E1000E_BAND_GAP_SQUELCH_BIAS        0x00050000u
#define E1000E_TXDCTL_REQUIRED_BIT_22       (1u << 22)
#define E1000E_TXDCTL_PREFETCH_MASK         0x0000003Fu
#define E1000E_TXDCTL_WRITE_BACK_MASK       0x003F0000u
#define E1000E_TXDCTL_FULL_WRITE_BACK       0x01010000u   /* write back every descriptor, granularity descriptors */
#define E1000E_TXDCTL_PREFETCH_MAXIMUM      0x0000001Fu
#define E1000E_TARC0_REQUIRED_BITS          (1u << 23 | 1u << 24 | 1u << 26 | 1u << 27)
#define E1000E_TARC1_REQUIRED_BITS          (1u << 24 | 1u << 26 | 1u << 30)
#define E1000E_TARC1_MULTIPLE_REQUESTS      (1u << 28)
#define E1000E_TCTL_MULTIPLE_REQUESTS       (1u << 28)
#define E1000E_RFCTL_NFS_FILTERS_OFF        (1u << 6 | 1u << 7)
#define E1000E_FILTER_DEBUG_KEEP_DMA_CLOCK  (1u << 12)
#define E1000E_TIPG_TRANSMIT_GAP_MASK       0x3FFu
#define E1000E_TIPG_GAP_10_HALF             0xFF
#define E1000E_TIPG_GAP_SLOW_FULL           0x0C
#define E1000E_TIPG_GAP_DEFAULT             0x08
#define E1000E_DESCRIPTOR_RING_STATUS       0xE4          /* PCI configuration space */
#define E1000E_DESCRIPTOR_FLUSH_REQUIRED    0x0100

/* PHY registers (Linux ich8lan.h, phy.h). */
#define E1000E_PHY_82577_CONFIG             22
#define E1000E_PHY_82577_CRS_ON_TRANSMIT    0x8000   /* needed for half duplex */
#define E1000E_PHY_82577_DOWNSHIFT          0x0C00
#define E1000E_PHY_82577_CONTROL_2          18
#define E1000E_PHY_82577_MDIX_MASK          0x0600
#define E1000E_PHY_82577_AUTOMATIC_MDIX     0x0400
#define E1000E_PHY_EMI_ADDRESS              0x10
#define E1000E_PHY_EMI_DATA                 0x11
#define E1000E_EMI_RECEIVE_CONFIG           0xB20C
#define E1000E_PHY_PORT_GENERAL_CONFIG      E1000E_PHY_REGISTER(769, 17)
#define E1000E_PHY_HOST_WAKE_UP             (1u << 4)
#define E1000E_PHY_SMBUS_CONTROL            E1000E_PHY_REGISTER(769, 23)
#define E1000E_PHY_SMBUS_FORCE              0x0001
#define E1000E_PHY_OEM_BITS                 E1000E_PHY_REGISTER(768, 25)
#define E1000E_PHY_OEM_LOW_POWER_LINK       0x0004
#define E1000E_PHY_OEM_GIGABIT_DISABLE      0x0040
#define E1000E_PHY_OEM_RESTART_AUTONEGOTIATION 0x0400
#define E1000E_PHY_POWER_MANAGEMENT         E1000E_PHY_REGISTER(770, 17)
#define E1000E_PHY_POWER_K1_CLOCK_REQUEST   0x0200
#define E1000E_PHY_POWER_K1_ENABLE          0x4000
#define E1000E_PHY_TIMEOUTS                 E1000E_PHY_REGISTER(770, 21)
#define E1000E_PHY_K1_EXIT_TIMEOUT_MASK     0x0FC0
#define E1000E_PHY_K1_EXIT_TIMEOUT          0x0F00
#define E1000E_PHY_PLL_CLOCK_GATE           E1000E_PHY_REGISTER(772, 28)
#define E1000E_PHY_PLL_CLOCK_GATE_MASK      0x07FF
#define E1000E_PHY_PLL_GATE_SLOW            0x03E8
#define E1000E_PHY_PLL_GATE_GIGABIT         0x00FA
#define E1000E_PHY_POINTER_GAP_REGISTER     E1000E_PHY_REGISTER(776, 20)
#define E1000E_PHY_POINTER_GAP_SHIFT        2
#define E1000E_PHY_POINTER_GAP_MASK         (0x3FFu << E1000E_PHY_POINTER_GAP_SHIFT)
#define E1000E_PHY_POINTER_GAP_MINIMUM      0x18
#define E1000E_PHY_POINTER_GAP_SLOW_LINK    0xC023
#define E1000E_PHY_ULP_CONFIG               E1000E_PHY_REGISTER(779, 16)
#define E1000E_PHY_ULP_START                0x0001
#define E1000E_PHY_ULP_CLEARED_BITS         0x1D74   /* indication, sticky, reset to SMBus, wake host, in-band exit, LANPHYPC, PERST bits */

#define E1000E_RESET_BLOCK_WAIT_MILLISECONDS    300   /* Linux: 30 x 10 ms */
#define E1000E_ULP_FIRMWARE_WAIT_MILLISECONDS   2500
#define E1000E_SMBUS_SETTLE_MILLISECONDS        50
#define E1000E_LANPHYPC_PULSE_MICROSECONDS      20
#define E1000E_LANPHYPC_DONE_MILLISECONDS       120   /* Linux: 20 polls of 5-6 ms */
#define E1000E_LANPHYPC_SETTLE_MILLISECONDS     30
#define E1000E_PHY_RESET_QUIET_MILLISECONDS     10
#define E1000E_K1_SETTLE_MICROSECONDS           1000
#define E1000E_ACCESS_PROBES                    2

/* I217 and the first I218 steppings have no ULP (Linux e1000_disable_ulp_lpt_lp). */
static int e1000e_pch_has_ultra_low_power(const e1000e_device_t *device) {
    uint16_t device_id = device->core.pci_device->device_id;
    return device_id != 0x153A && device_id != 0x153B && device_id != 0x15A0 && device_id != 0x15A1;
}

static void e1000e_update(e1000e_device_t *device, uint32_t offset, uint32_t clear, uint32_t set) {
    e1000_write(&device->core, offset, (e1000_read(&device->core, offset) & ~clear) | set);
}

static int e1000e_firmware_valid(e1000e_device_t *device) {
    return (e1000_read(&device->core, E1000E_FIRMWARE_SEMAPHORE) & E1000E_FIRMWARE_VALID) != 0;
}

/* The caller holds the PHY: these registers sit behind the PHY semaphore. */
static int e1000e_phy_update(e1000e_device_t *device, uint32_t phy_register, uint16_t clear, uint16_t set) {
    uint16_t value = 0;
    int result = e1000e_phy_read(device, phy_register, &value);
    if (result) return result;
    return e1000e_phy_write(device, phy_register, (uint16_t)((value & ~clear) | set));
}

int e1000e_pch_reset_allowed(e1000e_device_t *device) {
    volatile uint8_t *registers = device->core.registers;
    return SLEEP_UNTIL(mmio_read32(registers, E1000E_FIRMWARE_SEMAPHORE) & E1000E_FIRMWARE_PHY_RESET_ALLOWED,
                       E1000E_RESET_BLOCK_WAIT_MILLISECONDS) ? 0 : -EBUSY;
}

/* Linux e1000_toggle_lanphypc_pch_lpt: a full PHY power cycle that also returns the interconnect to PCIe mode. */
static void e1000e_pch_toggle_lanphypc(e1000e_device_t *device) {
    e1000e_update(device, E1000E_FEXTNVM3, E1000E_FEXTNVM3_PHY_CONFIG_COUNTER_MASK, E1000E_FEXTNVM3_PHY_CONFIG_COUNTER_50MS);
    uint32_t control = e1000_read(&device->core, E1000_CTRL);
    e1000_write(&device->core, E1000_CTRL, (control | E1000E_CTRL_LANPHYPC_OVERRIDE) & ~E1000E_CTRL_LANPHYPC_VALUE);
    poll_delay_microseconds(E1000E_LANPHYPC_PULSE_MICROSECONDS);
    e1000_write(&device->core, E1000_CTRL, control & ~(E1000E_CTRL_LANPHYPC_OVERRIDE | E1000E_CTRL_LANPHYPC_VALUE));
    volatile uint8_t *registers = device->core.registers;
    if (!SLEEP_UNTIL(mmio_read32(registers, E1000_CTRL_EXT) & E1000E_CTRL_EXT_LANPHYPC_DONE, E1000E_LANPHYPC_DONE_MILLISECONDS))
        network_driver_report_failure("e1000e", "LANPHYPC power cycle did not report completion");
    network_sleep_milliseconds(E1000E_LANPHYPC_SETTLE_MILLISECONDS);
}

static void e1000e_pch_set_mac_smbus(e1000e_device_t *device, int forced) {
    e1000e_update(device, E1000_CTRL_EXT, forced ? 0 : E1000E_CTRL_EXT_FORCE_SMBUS, forced ? E1000E_CTRL_EXT_FORCE_SMBUS : 0);
}

/* Linux e1000_phy_is_accessible_pchlan; without firmware the PHY and the MAC leave forced SMBus mode once the PHY answers. */
static int e1000e_pch_phy_accessible(e1000e_device_t *device) {
    int result = -EIO;
    for (int probe = 0; probe < E1000E_ACCESS_PROBES && result; probe++) result = e1000e_phy_identify(device);
    if (result) return 0;
    if (!e1000e_firmware_valid(device)) {
        e1000e_phy_update(device, E1000E_PHY_SMBUS_CONTROL, E1000E_PHY_SMBUS_FORCE, 0);   /* the switch always reports an MDI error */
        e1000e_pch_set_mac_smbus(device, 0);
    }
    return 1;
}

/* Linux e1000_reconfigure_k1_exit_timeout (Meteor Point and newer); the caller holds the PHY. */
static int e1000e_pch_configure_k1_exit_timeout(e1000e_device_t *device) {
    if (device->generation < E1000E_PCH_METEOR_POINT) return 0;
    e1000e_update(device, E1000E_FEXTNVM12, E1000E_FEXTNVM12_PHY_POWER_DOWN_MASK, E1000E_FEXTNVM12_PHY_POWER_DOWN_P1);
    poll_delay_microseconds(E1000E_K1_SETTLE_MICROSECONDS);
    return e1000e_phy_update(device, E1000E_PHY_TIMEOUTS, E1000E_PHY_K1_EXIT_TIMEOUT_MASK, E1000E_PHY_K1_EXIT_TIMEOUT);
}

/* With the management engine running, it leaves ULP itself once asked (Linux: up to 2.5 s, more than 1 s is a firmware bug). */
static int e1000e_pch_leave_ultra_low_power_by_firmware(e1000e_device_t *device) {
    e1000e_update(device, E1000E_HOST_TO_ME, E1000E_HOST_TO_ME_ULP, E1000E_HOST_TO_ME_ENFORCE_SETTINGS);
    volatile uint8_t *registers = device->core.registers;
    int done = SLEEP_UNTIL(!(mmio_read32(registers, E1000E_FIRMWARE_SEMAPHORE) & E1000E_FIRMWARE_ULP_CONFIG_DONE),
                           E1000E_ULP_FIRMWARE_WAIT_MILLISECONDS);
    e1000e_update(device, E1000E_HOST_TO_ME, E1000E_HOST_TO_ME_ENFORCE_SETTINGS, 0);
    return done ? 0 : -ETIMEDOUT;
}

/* Without firmware (Linux e1000_disable_ulp_lpt_lp, force): power-cycle the PHY, leave SMBus, re-enable K1, clear the ULP setup. */
static int e1000e_pch_leave_ultra_low_power_by_software(e1000e_device_t *device) {
    int result = e1000e_phy_acquire(device);
    if (result) return result;
    e1000e_pch_toggle_lanphypc(device);
    device->phy_retry = 0;
    uint16_t smbus_control = 0;
    result = e1000e_phy_read(device, E1000E_PHY_SMBUS_CONTROL, &smbus_control);
    if (result) {
        e1000e_pch_set_mac_smbus(device, 1);   /* the MAC may be in PCIe mode: reach the PHY over SMBus */
        network_sleep_milliseconds(E1000E_SMBUS_SETTLE_MILLISECONDS);
        result = e1000e_phy_read(device, E1000E_PHY_SMBUS_CONTROL, &smbus_control);
    }
    if (!result) e1000e_phy_write(device, E1000E_PHY_SMBUS_CONTROL, smbus_control & ~E1000E_PHY_SMBUS_FORCE);
    device->phy_retry = 1;
    if (!result) {
        e1000e_pch_set_mac_smbus(device, 0);
        result = e1000e_phy_update(device, E1000E_PHY_POWER_MANAGEMENT, 0, E1000E_PHY_POWER_K1_ENABLE);
    }
    if (!result) result = e1000e_phy_update(device, E1000E_PHY_ULP_CONFIG, E1000E_PHY_ULP_CLEARED_BITS, 0);
    if (!result) result = e1000e_phy_update(device, E1000E_PHY_ULP_CONFIG, 0, E1000E_PHY_ULP_START);
    if (!result) e1000e_update(device, E1000E_FEXTNVM7, E1000E_FEXTNVM7_DISABLE_SMBUS_PERST, 0);
    e1000e_phy_release(device);
    if (result) return result;
    return e1000e_phy_reset(device);
}

/* The state of ULP is unknown after boot, another OS or a resume, so it is always left (Linux forces it too). */
static int e1000e_pch_leave_ultra_low_power(e1000e_device_t *device) {
    if (!e1000e_pch_has_ultra_low_power(device)) return 0;
    if (e1000e_firmware_valid(device)) return e1000e_pch_leave_ultra_low_power_by_firmware(device);
    int result = e1000e_pch_leave_ultra_low_power_by_software(device);
    if (!result) network_sleep_milliseconds(E1000E_SMBUS_SETTLE_MILLISECONDS);
    return result;
}

/* The PHY did not answer: try the MAC in SMBus mode, then a LANPHYPC power cycle in either mode. The caller holds the PHY. */
static int e1000e_pch_reach_phy(e1000e_device_t *device) {
    if (e1000e_pch_phy_accessible(device)) return 0;
    e1000e_pch_set_mac_smbus(device, 1);
    network_sleep_milliseconds(E1000E_SMBUS_SETTLE_MILLISECONDS);
    if (e1000e_pch_phy_accessible(device)) return 0;
    if (e1000e_pch_reset_allowed(device)) {
        network_driver_report_failure("e1000e", "the management engine blocks the LANPHYPC power cycle");
        return -EBUSY;
    }
    e1000e_pch_toggle_lanphypc(device);
    if (e1000e_pch_phy_accessible(device)) return 0;
    e1000e_pch_set_mac_smbus(device, 0);   /* the power cycle left SMBus mode in the PHY: the MAC follows */
    network_sleep_milliseconds(E1000E_SMBUS_SETTLE_MILLISECONDS);
    return e1000e_pch_phy_accessible(device) ? 0 : -EIO;
}

int e1000e_pch_prepare_phy(e1000e_device_t *device) {
    e1000e_update(device, E1000E_EXTENDED_CONFIG_CONTROL, 0, E1000E_EXTENDED_CONFIG_GATE_PHY);   /* software configures the PHY */
    if (e1000e_pch_leave_ultra_low_power(device)) network_driver_report_failure("e1000e", "could not take the PHY out of ultra low power");
    int result = e1000e_phy_acquire(device);
    if (result) return result;
    device->phy_retry = 0;
    if (e1000e_pch_configure_k1_exit_timeout(device)) network_driver_report_failure("e1000e", "K1 exit timeout not set");
    result = e1000e_pch_reach_phy(device);
    device->phy_retry = 1;
    e1000e_phy_release(device);
    if (result) return result;
    if (e1000e_pch_reset_allowed(device)) {
        network_driver_report_failure("e1000e", "the management engine blocks the PHY reset");
        return -EBUSY;
    }
    result = e1000e_phy_reset(device);
    if (result || device->generation < E1000E_PCH_METEOR_POINT) return result;
    result = e1000e_phy_acquire(device);
    if (result) return result;
    result = e1000e_pch_configure_k1_exit_timeout(device);
    e1000e_phy_release(device);
    return result;
}

/* Linux e1000_oem_bits_config_ich8lan (D0): copies the MAC's gigabit-disable and low-power-link choices into the PHY. */
static int e1000e_pch_apply_oem_bits(e1000e_device_t *device) {
    uint32_t phy_control = e1000_read(&device->core, E1000E_PHY_CONTROL);
    uint16_t set = E1000E_PHY_OEM_RESTART_AUTONEGOTIATION;
    if (phy_control & E1000E_PHY_CONTROL_GIGABIT_DISABLE) set |= E1000E_PHY_OEM_GIGABIT_DISABLE;
    if (phy_control & E1000E_PHY_CONTROL_D0_LOW_POWER_LINK) set |= E1000E_PHY_OEM_LOW_POWER_LINK;
    return e1000e_phy_update(device, E1000E_PHY_OEM_BITS, E1000E_PHY_OEM_GIGABIT_DISABLE | E1000E_PHY_OEM_LOW_POWER_LINK, set);
}

int e1000e_pch_after_phy_reset(e1000e_device_t *device) {
    if (e1000e_pch_reset_allowed(device)) return 0;
    network_sleep_milliseconds(E1000E_PHY_RESET_QUIET_MILLISECONDS);
    int result = e1000e_phy_acquire(device);
    if (result) return result;
    result = e1000e_phy_update(device, E1000E_PHY_PORT_GENERAL_CONFIG, E1000E_PHY_HOST_WAKE_UP, 0);
    int software_configured = (e1000_read(&device->core, E1000E_FEXTNVM) & E1000E_FEXTNVM_SOFTWARE_CONFIG) != 0;
    if (!result && software_configured) result = e1000e_pch_apply_oem_bits(device);
    e1000e_phy_release(device);
    if (software_configured)
        log_write(LOG_WARNING, "[e1000e] NVM asks for a software PHY configuration from its extended region; not applied (docs/drivers/network.md)");
    return result;
}

void e1000e_pch_flush_descriptor_rings(e1000e_device_t *device) {
    if (device->generation < E1000E_PCH_SUNRISE_POINT) return;
    e1000e_update(device, E1000E_FEXTNVM11, 0, E1000E_FEXTNVM11_DISABLE_MULR_FIX);
    const pci_device_t *pci_device = device->core.pci_device;
    if (!(pci_configuration_read16(pci_device, E1000E_DESCRIPTOR_RING_STATUS) & E1000E_DESCRIPTOR_FLUSH_REQUIRED)) return;
    if (!e1000_read(&device->core, E1000_TDLEN)) return;
    e1000_flush_transmit_ring(&device->core);
    if (pci_configuration_read16(pci_device, E1000E_DESCRIPTOR_RING_STATUS) & E1000E_DESCRIPTOR_FLUSH_REQUIRED)
        e1000_flush_receive_ring(&device->core);
}

static void e1000e_pch_configure_transmit_queues(e1000e_device_t *device) {
    uint32_t transmit_queues[] = { E1000E_TRANSMIT_DESCRIPTOR_CONTROL_0, E1000E_TRANSMIT_DESCRIPTOR_CONTROL_1 };
    for (uint32_t queue = 0; queue < sizeof(transmit_queues) / sizeof(transmit_queues[0]); queue++)
        e1000e_update(device, transmit_queues[queue], E1000E_TXDCTL_WRITE_BACK_MASK | E1000E_TXDCTL_PREFETCH_MASK,
                      E1000E_TXDCTL_REQUIRED_BIT_22 | E1000E_TXDCTL_FULL_WRITE_BACK | E1000E_TXDCTL_PREFETCH_MAXIMUM);
    e1000e_update(device, E1000E_TRANSMIT_ARBITRATION_0, 0, E1000E_TARC0_REQUIRED_BITS);
    int multiple_requests = (e1000_read(&device->core, E1000_TCTL) & E1000E_TCTL_MULTIPLE_REQUESTS) != 0;
    e1000e_update(device, E1000E_TRANSMIT_ARBITRATION_1, multiple_requests ? E1000E_TARC1_MULTIPLE_REQUESTS : 0,
                  E1000E_TARC1_REQUIRED_BITS | (multiple_requests ? 0 : E1000E_TARC1_MULTIPLE_REQUESTS));
}

void e1000e_pch_configure_mac(e1000e_device_t *device) {
    e1000e_update(device, E1000_CTRL_EXT, 0,
                  E1000E_CTRL_EXT_REQUIRED_BIT_22 | E1000E_CTRL_EXT_PHY_POWER_DOWN | E1000E_CTRL_EXT_RELAXED_ORDERING_OFF);
    e1000e_pch_configure_transmit_queues(device);
    e1000e_update(device, E1000E_RECEIVE_FILTER_CONTROL, 0, E1000E_RFCTL_NFS_FILTERS_OFF);
    e1000e_update(device, E1000E_PACKET_BUFFER_ECC_STATUS, 0, E1000E_ECC_ENABLE);
    e1000e_update(device, E1000_CTRL, 0, E1000E_CTRL_MEMORY_ERROR_HANDLING);
    e1000e_update(device, E1000E_KUMERAN_BAND_GAP, 0, E1000E_BAND_GAP_SQUELCH_BIAS);
    if (device->generation >= E1000E_PCH_TIGER_POINT) e1000e_update(device, E1000E_FILTER_DEBUG, 0, E1000E_FILTER_DEBUG_KEEP_DMA_CLOCK);
    if (device->generation == E1000E_PCH_SUNRISE_POINT) e1000e_update(device, E1000E_IOSF_PORT_CONFIG, 0, E1000E_IOSF_RECEIVE_THRESHOLD_HEX);
    if (device->generation >= E1000E_PCH_SUNRISE_POINT && device->core.interrupt_mode == PCI_INTERRUPT_LEGACY) {
        e1000e_update(device, E1000E_FEXTNVM7, 0, E1000E_FEXTNVM7_SIDE_CLOCK_UNGATE);
        e1000e_update(device, E1000E_FEXTNVM9, 0, E1000E_FEXTNVM9_IOSF_CLOCK_GATE_OFF | E1000E_FEXTNVM9_IOSF_CLOCK_REQUEST_OFF);
    }
}

int e1000e_pch_setup_copper(e1000e_device_t *device) {
    int result = e1000e_phy_update(device, E1000E_PHY_82577_CONFIG, 0, E1000E_PHY_82577_CRS_ON_TRANSMIT | E1000E_PHY_82577_DOWNSHIFT);
    if (result) return result;
    return e1000e_phy_update(device, E1000E_PHY_82577_CONTROL_2, E1000E_PHY_82577_MDIX_MASK, E1000E_PHY_82577_AUTOMATIC_MDIX);
}

static int e1000e_pch_write_emi(e1000e_device_t *device, uint16_t address, uint16_t value) {
    int result = e1000e_phy_write(device, E1000E_PHY_EMI_ADDRESS, address);
    return result ? result : e1000e_phy_write(device, E1000E_PHY_EMI_DATA, value);
}

/* Linux: wider inter-packet gap at 10 half duplex, receive latency, PLL clock gating, K1 and the pointer gap of the new speed. */
static int e1000e_pch_tune_for_speed(e1000e_device_t *device) {
    uint32_t status = e1000_read(&device->core, E1000_STATUS);
    uint32_t speed = e1000_link_speed_megabits(status);
    int full_duplex = (status & E1000_STATUS_FD) != 0;
    uint32_t gap = E1000E_TIPG_GAP_DEFAULT;
    if (!full_duplex && speed == 10) gap = E1000E_TIPG_GAP_10_HALF;
    else if (device->generation >= E1000E_PCH_SUNRISE_POINT && full_duplex && speed != 1000) gap = E1000E_TIPG_GAP_SLOW_FULL;
    e1000e_update(device, E1000_TIPG, E1000E_TIPG_TRANSMIT_GAP_MASK, gap);
    int result = e1000e_pch_write_emi(device, E1000E_EMI_RECEIVE_CONFIG, gap == E1000E_TIPG_GAP_10_HALF ? 0 : 1);
    if (!result) result = e1000e_phy_update(device, E1000E_PHY_PLL_CLOCK_GATE, E1000E_PHY_PLL_CLOCK_GATE_MASK,
                                            speed == 1000 ? E1000E_PHY_PLL_GATE_GIGABIT : E1000E_PHY_PLL_GATE_SLOW);
    if (!result && speed == 1000) result = e1000e_phy_update(device, E1000E_PHY_POWER_MANAGEMENT, 0, E1000E_PHY_POWER_K1_CLOCK_REQUEST);
    if (result || device->generation < E1000E_PCH_SUNRISE_POINT) return result;
    if (speed != 1000) return e1000e_phy_write(device, E1000E_PHY_POINTER_GAP_REGISTER, E1000E_PHY_POINTER_GAP_SLOW_LINK);
    uint16_t pointer_gap = 0;
    result = e1000e_phy_read(device, E1000E_PHY_POINTER_GAP_REGISTER, &pointer_gap);
    if (result || ((pointer_gap & E1000E_PHY_POINTER_GAP_MASK) >> E1000E_PHY_POINTER_GAP_SHIFT) >= E1000E_PHY_POINTER_GAP_MINIMUM) return result;
    return e1000e_phy_write(device, E1000E_PHY_POINTER_GAP_REGISTER,
                            (uint16_t)((pointer_gap & ~E1000E_PHY_POINTER_GAP_MASK) | E1000E_PHY_POINTER_GAP_MINIMUM << E1000E_PHY_POINTER_GAP_SHIFT));
}

int e1000e_pch_link_changed(e1000e_device_t *device, int link_up) {
    int result = link_up ? e1000e_pch_tune_for_speed(device) : 0;
    e1000e_update(device, E1000E_FEXTNVM4, E1000E_FEXTNVM4_BEACON_DURATION_MASK, E1000E_FEXTNVM4_BEACON_DURATION_8US);
    if (device->generation == E1000E_PCH_SUNRISE_POINT) {
        int k1_off = (e1000_read(&device->core, E1000E_PCIE_ANALOG_CONFIG) & E1000E_FEXTNVM6_K1_OFF_ENABLE) != 0;
        e1000e_update(device, E1000E_FEXTNVM6, k1_off ? 0 : E1000E_FEXTNVM6_K1_OFF_ENABLE, k1_off ? E1000E_FEXTNVM6_K1_OFF_ENABLE : 0);
    }
    return result;
}
