/* kernel/drivers/network/intel/e1000e/e1000e_phy.h — e1000e PHY access, link setup and link recovery, plus the PCH (I217/I218/I219) workarounds (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include "drivers/network/intel/e1000/e1000.h"
#include "net/core/network_timer.h"
#include "lib/locks/sleep_lock.h"

#define E1000E_EXTENDED_CONFIG_CONTROL       0x0F00
#define E1000E_EXTENDED_CONFIG_SOFTWARE_FLAG (1u << 5)   /* PCH: software flag; 82574: MDIO software ownership */
#define E1000E_FIRMWARE_SEMAPHORE            0x5B54
#define E1000E_FIRMWARE_VALID                (1u << 15)  /* the management engine runs */
#define E1000E_FIRMWARE_PHY_RESET_ALLOWED    (1u << 6)
#define E1000E_STATUS_SPEED_SHIFT            6
#define E1000E_STATUS_SPEED_MASK             3u
#define E1000E_STATUS_SPEED_1000             2u

/* MAC families, oldest first; the PCH ones follow Linux e1000e's board_pch_* types. */
typedef enum {
    E1000E_DISCRETE,           /* 82574L/82583V: PHY on the same chip at MDIO address 1 */
    E1000E_PCH_LYNX_POINT,     /* I217, I218 */
    E1000E_PCH_SUNRISE_POINT,  /* I219 1-5 and 12 */
    E1000E_PCH_CANNON_POINT,   /* I219 6-11 */
    E1000E_PCH_TIGER_POINT,    /* I219 13-15 */
    E1000E_PCH_ALDER_POINT,    /* I219 16, 17, 19, 22, 23 */
    E1000E_PCH_METEOR_POINT,   /* I219 18, 20, 21, 24-29 */
} e1000e_generation_t;

typedef struct {
    e1000_device_t      core;              /* first: the shared core hands &core to the link hook */
    e1000e_generation_t generation;
    uint32_t            phy_identifier;    /* PHY ID registers, revision bits cleared; 0 until the PHY answered */
    uint8_t             phy_retry;         /* MDIC retries are off while probing whether the PHY answers */
    uint8_t             recovery_attempts; /* PHY re-initialisations since the PHY last answered */
    uint8_t             stopped;           /* suspended or shut down: the link hook and timer leave the PHY alone */
    uint8_t             link_up;           /* last state the link hook reported */
    network_timer_t     link_check_timer;
    sleep_lock_t        phy_lock;          /* one PHY user at a time: network thread, probe, resume */
} e1000e_device_t;

static inline int e1000e_is_chipset(const e1000e_device_t *device) { return device->generation != E1000E_DISCRETE; }

/* Takes the PHY lock and the hardware semaphore shared with firmware; 0 or -ETIMEDOUT. */
int  e1000e_phy_acquire(e1000e_device_t *device);
void e1000e_phy_release(e1000e_device_t *device);
/* Paged register numbers as Linux PHY_REG(page, register); 0 or a negative errno. The caller holds the PHY. */
#define E1000E_PHY_REGISTER(page, number) (((uint32_t)(page) << 5) | (number))
int  e1000e_phy_read(e1000e_device_t *device, uint32_t phy_register, uint16_t *value);
int  e1000e_phy_write(e1000e_device_t *device, uint32_t phy_register, uint16_t value);
/* Reads the PHY ID; 0 when the PHY answers (and matches the ID read before), else a negative errno. The caller holds the PHY. */
int  e1000e_phy_identify(e1000e_device_t *device);
/* Pulses CTRL.PHY_RST and waits for the configuration load; the caller does not hold the PHY. */
int  e1000e_phy_reset(e1000e_device_t *device);
/* Waits for the NVM to load the configuration after a MAC or PHY reset; a timeout is reported, not fatal. */
void e1000e_wait_for_configuration(e1000e_device_t *device);
/* After the MAC reset: copper settings and autonegotiation; links come up later through the link-change interrupt. */
int  e1000e_phy_setup_link(e1000e_device_t *device);
/* Probe: initializes the timer and the lock and hooks the link handler into the shared core. */
void e1000e_phy_attach(e1000e_device_t *device);

/* e1000e_pch.c: the chipset parts. All return 0 or a negative errno. */
int  e1000e_pch_reset_allowed(e1000e_device_t *device);
/* Linux e1000_init_phy_workarounds_pchlan: ULP off, MAC-PHY link out of SMBus mode (LANPHYPC power cycle if needed). */
int  e1000e_pch_prepare_phy(e1000e_device_t *device);
/* Linux e1000_post_phy_reset_ich8lan: host wake-up bit, OEM bits; the caller does not hold the PHY. */
int  e1000e_pch_after_phy_reset(e1000e_device_t *device);
/* Linux e1000_flush_desc_rings: Sunrise Point and newer hang if a reset finds descriptors in flight. */
void e1000e_pch_flush_descriptor_rings(e1000e_device_t *device);
/* Linux e1000_initialize_hw_bits_ich8lan and the per-generation errata bits, after every MAC reset. */
void e1000e_pch_configure_mac(e1000e_device_t *device);
/* Copper link settings of the I217/I219 PHY (Linux e1000_copper_link_setup_82577); the caller holds the PHY. */
int  e1000e_pch_setup_copper(e1000e_device_t *device);
/* Linux e1000_check_for_copper_link_ich8lan workarounds for the new link state; the caller holds the PHY. */
int  e1000e_pch_link_changed(e1000e_device_t *device, int link_up);
