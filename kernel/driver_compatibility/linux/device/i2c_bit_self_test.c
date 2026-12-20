/* kernel/driver_compatibility/linux/device/i2c_bit_self_test.c — boot self-test: Linux's i2c-algo-bit reads an EDID over DDC from a simulated EEPROM. */
#include <linux/i2c.h>
#include <linux/i2c-algo-bit.h>
#include <linux/string.h>
#include <drm/drm_edid.h>
#include "driver_compatibility/linux/internal.h"

#define DDC_ADDRESS        0x50   /* VESA E-DDC: the EDID EEPROM's 7-bit address */
#define BITS_PER_BYTE      8
#define HALF_CLOCK_MICROSECONDS 1
#define EDID_VERSION_BYTE  18
#define EDID_REVISION_BYTE 19
#define EDID_EXTENSIONS_BYTE (EDID_LENGTH - 2)
#define EDID_CHECKSUM_BYTE (EDID_LENGTH - 1)
#define EDID_VERSION       1    /* every EDID base block is version 1.x */
#define EDID_REVISION      4

static const u8 edid_header[] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };

/* What the EEPROM's I2C slave does on the next SCL edge. */
enum eeprom_phase {
    EEPROM_IDLE,                /* not addressed: ignores clocks until the next START */
    EEPROM_RECEIVE,             /* shifting in a byte from the master */
    EEPROM_ACKNOWLEDGE,         /* pulling SDA low for the ninth clock */
    EEPROM_TRANSMIT,            /* shifting out a byte, MSB first */
    EEPROM_MASTER_ACKNOWLEDGE,  /* SDA released; the master ACKs for more or NACKs to stop */
};

/* Two open-drain lines: SDA is low when either side pulls it low; only the master drives SCL. */
struct simulated_eeprom {
    bool              clock;
    bool              master_data;
    bool              eeprom_data;
    bool              address_byte;
    bool              reading;
    bool              master_acknowledged;
    enum eeprom_phase phase;
    u8                shift;
    u8                bits;
    u8                offset;
    u8                contents[EDID_LENGTH];
};

static struct simulated_eeprom eeprom;

static bool data_line(void)
{
    return eeprom.master_data && eeprom.eeprom_data;
}

static void byte_load(void)
{
    eeprom.shift = eeprom.contents[eeprom.offset++ % EDID_LENGTH];
    eeprom.bits = 0;
    eeprom.phase = EEPROM_TRANSMIT;
}

static void bit_output(void)
{
    eeprom.eeprom_data = eeprom.shift & 0x80;
    eeprom.shift <<= 1;
    eeprom.bits++;
}

/* The ninth clock follows: an address byte for us, or a data byte (the EDID offset), is acknowledged. */
static void byte_received(void)
{
    if (eeprom.address_byte) {
        eeprom.address_byte = false;
        eeprom.reading = eeprom.shift & 1;
        if ((eeprom.shift >> 1) != DDC_ADDRESS) {
            eeprom.phase = EEPROM_IDLE;
            return;
        }
    } else {
        eeprom.offset = eeprom.shift;
    }
    eeprom.phase = EEPROM_ACKNOWLEDGE;
    eeprom.eeprom_data = false;
}

static void clock_rising(void)
{
    if (eeprom.phase == EEPROM_RECEIVE) {
        eeprom.shift = (u8)(eeprom.shift << 1 | data_line());
        eeprom.bits++;
    } else if (eeprom.phase == EEPROM_MASTER_ACKNOWLEDGE) {
        eeprom.master_acknowledged = !data_line();
    }
}

static void clock_falling(void)
{
    switch (eeprom.phase) {
    case EEPROM_RECEIVE:
        if (eeprom.bits == BITS_PER_BYTE)
            byte_received();
        break;
    case EEPROM_ACKNOWLEDGE:
        eeprom.eeprom_data = true;
        if (!eeprom.reading) {
            eeprom.phase = EEPROM_RECEIVE;
            eeprom.shift = eeprom.bits = 0;
            break;
        }
        byte_load();
        bit_output();
        break;
    case EEPROM_TRANSMIT:
        if (eeprom.bits < BITS_PER_BYTE) {
            bit_output();
            break;
        }
        eeprom.eeprom_data = true;
        eeprom.phase = EEPROM_MASTER_ACKNOWLEDGE;
        break;
    case EEPROM_MASTER_ACKNOWLEDGE:
        if (!eeprom.master_acknowledged) {
            eeprom.phase = EEPROM_IDLE;
            break;
        }
        byte_load();
        bit_output();
        break;
    case EEPROM_IDLE:
        break;
    }
}

/* SDA falling while SCL is high is START (or a repeated START), rising is STOP. */
static void set_data(void *context, int state)
{
    (void)context;
    bool before = data_line();
    eeprom.master_data = state;
    if (!eeprom.clock || before == data_line())
        return;
    eeprom.eeprom_data = true;
    eeprom.phase = data_line() ? EEPROM_IDLE : EEPROM_RECEIVE;
    eeprom.address_byte = true;
    eeprom.shift = eeprom.bits = 0;
}

static void set_clock(void *context, int state)
{
    (void)context;
    if (eeprom.clock == (bool)state)
        return;
    eeprom.clock = state;
    if (eeprom.clock)
        clock_rising();
    else
        clock_falling();
}

static int get_data(void *context)
{
    (void)context;
    return data_line();
}

static int get_clock(void *context)
{
    (void)context;
    return eeprom.clock;
}

/* A version 1.4 base block without extensions, valid header and checksum; the rest is a counting pattern the read must reproduce. */
static void contents_fill(void)
{
    u8 sum = 0;
    for (int index = 0; index < EDID_CHECKSUM_BYTE; index++)
        eeprom.contents[index] = (u8)index;
    memcpy(eeprom.contents, edid_header, sizeof(edid_header));
    eeprom.contents[EDID_VERSION_BYTE] = EDID_VERSION;
    eeprom.contents[EDID_REVISION_BYTE] = EDID_REVISION;
    eeprom.contents[EDID_EXTENSIONS_BYTE] = 0;
    for (int index = 0; index < EDID_CHECKSUM_BYTE; index++)
        sum += eeprom.contents[index];
    eeprom.contents[EDID_CHECKSUM_BYTE] = (u8)-sum;
}

/* drm_edid.c's DDC read: write the offset, then read the block after a repeated START. */
static bool edid_read(struct i2c_adapter *adapter, u8 *block)
{
    u8 offset = 0;
    struct i2c_msg messages[] = {
        { .addr = DDC_ADDRESS, .flags = 0, .len = 1, .buf = &offset },
        { .addr = DDC_ADDRESS, .flags = I2C_M_RD, .len = EDID_LENGTH, .buf = block },
    };
    return i2c_transfer(adapter, messages, ARRAY_SIZE(messages)) == ARRAY_SIZE(messages);
}

bool linux_compatibility_i2c_bit_self_test(void)
{
    static struct i2c_algo_bit_data lines = {
        .setsda = set_data, .setscl = set_clock, .getsda = get_data, .getscl = get_clock,
        .udelay = HALF_CLOCK_MICROSECONDS, .timeout = HZ / 10,
    };
    static struct i2c_adapter adapter = { .name = "ddc-self-test", .algo_data = &lines, .nr = -1 };
    static u8 block[EDID_LENGTH];
    eeprom = (struct simulated_eeprom){ .clock = true, .master_data = true, .eeprom_data = true };
    contents_fill();
    if (i2c_bit_add_numbered_bus(&adapter))
        return false;
    bool present = drm_probe_ddc(&adapter);
    bool read = edid_read(&adapter, block);
    i2c_del_adapter(&adapter);
    const struct drm_edid *edid = read ? drm_edid_alloc(block, EDID_LENGTH) : NULL;
    bool valid = edid && drm_edid_valid(edid) && !memcmp(block, eeprom.contents, EDID_LENGTH);
    drm_edid_free(edid);
    return present && valid;
}
