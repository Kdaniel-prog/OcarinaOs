/* kernel/drivers/network/mii.h — IEEE 802.3 clause 22 PHY registers shared by the e1000e, igc and r8169 PHY code (see docs/drivers/network.md). */
#pragma once

#define MII_BMCR                 0x00   /* basic mode control */
#define MII_BMSR                 0x01   /* basic mode status */
#define MII_PHYSID1              0x02
#define MII_PHYSID2              0x03
#define MII_ADVERTISE            0x04   /* 10/100 advertisement */
#define MII_CTRL1000             0x09   /* 1000BASE-T control */

#define BMCR_ANRESTART           0x0200
#define BMCR_POWERDOWN           0x0800
#define BMCR_ANENABLE            0x1000
#define BMCR_RESET               0x8000
#define BMSR_LSTATUS             0x0004   /* latched low: read twice for the current state */

#define ADVERTISE_10HALF         0x0020
#define ADVERTISE_10FULL         0x0040
#define ADVERTISE_100HALF        0x0080
#define ADVERTISE_100FULL        0x0100
#define ADVERTISE_PAUSE_CAP      0x0400
#define ADVERTISE_PAUSE_ASYM     0x0800
#define ADVERTISE_ALL_10_100     (ADVERTISE_10HALF | ADVERTISE_10FULL | ADVERTISE_100HALF | ADVERTISE_100FULL)
#define ADVERTISE_1000HALF       0x0100
#define ADVERTISE_1000FULL       0x0200

#define MII_PHY_IDENTIFIER(identifier_high, identifier_low) (((uint32_t)(identifier_high) << 16) | (identifier_low))
#define MII_PHY_REVISION_MASK    0xFFFFFFF0u
