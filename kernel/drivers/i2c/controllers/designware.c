/* kernel/drivers/i2c/controllers/designware.c — Synopsys DesignWare I2C master: timings, FIFO transfers, aborts, timeout recovery (see docs/drivers/i2c.md). */
#include "designware.h"
#include "hal/cpu/poll.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/serial.h"
#include <stddef.h>

/* Register offsets (DesignWare DW_apb_i2c databook; Linux i2c-designware-core.h uses the same names). */
#define IC_CON               0x00
#define IC_TAR               0x04
#define IC_DATA_CMD          0x10
#define IC_SS_SCL_HCNT       0x14
#define IC_SS_SCL_LCNT       0x18
#define IC_FS_SCL_HCNT       0x1C
#define IC_FS_SCL_LCNT       0x20
#define IC_INTR_STAT         0x2C
#define IC_INTR_MASK         0x30
#define IC_RAW_INTR_STAT     0x34
#define IC_RX_TL             0x38
#define IC_TX_TL             0x3C
#define IC_CLR_INTR          0x40
#define IC_CLR_RX_UNDER      0x44
#define IC_CLR_RX_OVER       0x48
#define IC_CLR_TX_OVER       0x4C
#define IC_CLR_TX_ABRT       0x54
#define IC_CLR_STOP_DET      0x60
#define IC_ENABLE            0x6C
#define IC_STATUS            0x70
#define IC_TXFLR             0x74
#define IC_RXFLR             0x78
#define IC_SDA_HOLD          0x7C
#define IC_TX_ABRT_SOURCE    0x80
#define IC_ENABLE_STATUS     0x9C
#define IC_COMP_PARAM_1      0xF4
#define IC_COMP_VERSION      0xF8
#define IC_COMP_TYPE         0xFC

#define IC_COMP_TYPE_VALUE         0x44570140   /* "DW" + 0x0140 */
#define IC_SDA_HOLD_MINIMUM_VERSION 0x3131312A  /* "111*": IC_SDA_HOLD exists from version 1.11 */
#define IC_SDA_HOLD_RECEIVE_SHIFT  16
#define IC_SDA_HOLD_RECEIVE_MASK   0x00FF0000u

#define IC_CON_MASTER              0x0001
#define IC_CON_SPEED_STANDARD      0x0002
#define IC_CON_SPEED_FAST          0x0004
#define IC_CON_TEN_BIT_MASTER      0x0010
#define IC_CON_RESTART_ENABLE      0x0020
#define IC_CON_SLAVE_DISABLE       0x0040
#define IC_TAR_TEN_BIT_MASTER      0x1000
#define IC_DATA_CMD_READ           0x0100
#define IC_DATA_CMD_STOP           0x0200
#define IC_DATA_CMD_RESTART        0x0400
#define IC_ENABLE_ENABLE           0x0001
#define IC_ENABLE_ABORT            0x0002
#define IC_STATUS_ACTIVITY         0x0001

#define IC_INTR_RX_UNDER           0x0001
#define IC_INTR_RX_OVER            0x0002
#define IC_INTR_RX_FULL            0x0004
#define IC_INTR_TX_OVER            0x0008
#define IC_INTR_TX_EMPTY           0x0010
#define IC_INTR_TX_ABRT            0x0040
#define IC_INTR_STOP_DET           0x0200
#define IC_INTR_ERRORS             (IC_INTR_RX_UNDER | IC_INTR_RX_OVER | IC_INTR_TX_OVER)
#define IC_INTR_TRANSFER           (IC_INTR_RX_FULL | IC_INTR_TX_ABRT | IC_INTR_STOP_DET)

#define IC_ABRT_ADDRESS_NOACK      0x0007       /* 7-bit address, 10-bit first or second byte */
#define IC_ABRT_DATA_NOACK         0x0008
#define IC_ABRT_ARBITRATION_LOST   0x1000

#define FIFO_DEPTH_FIELD_MASK      0xFF
#define TRANSMIT_DEPTH_SHIFT       16
#define RECEIVE_DEPTH_SHIFT        8
#define ALL_ONES                   0xFFFFFFFFu

/* I2C specification (UM10204 table 10) minimum periods and Linux's default fall time, in nanoseconds. */
#define STANDARD_HOLD_START_NANOSECONDS 4000
#define STANDARD_LOW_NANOSECONDS        4700
#define FAST_HOLD_START_NANOSECONDS     600
#define FAST_LOW_NANOSECONDS            1300
#define FALL_NANOSECONDS                300
#define NANOSECONDS_PER_MILLISECOND     1000000ULL
#define HIGH_COUNT_SYNCHRONIZATION      3       /* IC_HCNT + 3 >= clock x (tHD;STA + tf) */
#define LOW_COUNT_SYNCHRONIZATION       1       /* IC_LCNT + 1 >= clock x (tLOW + tf) */

#define TRANSFER_TIMEOUT_MILLISECONDS   1000    /* Linux adapter timeout: HZ */
#define BUS_IDLE_TIMEOUT_MILLISECONDS   20      /* Linux i2c_dw_wait_bus_not_busy */
#define DISABLE_TIMEOUT_MILLISECONDS    25      /* Linux: 100 tries of up to 250 us */
#define ABORT_TIMEOUT_MILLISECONDS      10

/* One combined transfer: which command goes into the FIFO next and which byte comes out next. */
typedef struct {
    i2c_message_t *messages;
    uint32_t       count;
    uint32_t       write_message, write_offset;
    uint32_t       read_message, read_offset;
    uint32_t       outstanding_reads;
    int            error;
    int            stopped;
} transfer_t;

/* Linux i2c_dw_scl_hcnt and i2c_dw_scl_lcnt, rounded to the closest count. */
static uint16_t clock_count(uint32_t clock_kilohertz, uint32_t nanoseconds, uint32_t synchronization) {
    uint64_t cycles = ((uint64_t)clock_kilohertz * nanoseconds + NANOSECONDS_PER_MILLISECOND / 2) / NANOSECONDS_PER_MILLISECOND;
    return cycles > synchronization ? (uint16_t)(cycles - synchronization) : 1;
}

static void timing_compute(designware_timing_t *timing, uint32_t clock_kilohertz, uint32_t hold_start, uint32_t low) {
    if (timing->high_count && timing->low_count) return;   // the firmware's values win (SSCN, FMCN)
    timing->high_count = clock_count(clock_kilohertz, hold_start + FALL_NANOSECONDS, HIGH_COUNT_SYNCHRONIZATION);
    timing->low_count = clock_count(clock_kilohertz, low + FALL_NANOSECONDS, LOW_COUNT_SYNCHRONIZATION);
}

static int enable_cleared(const designware_controller_t *controller) {
    return !(designware_register_read(controller, IC_ENABLE_STATUS) & IC_ENABLE_ENABLE);
}

/* The core finishes the byte on the wire before it reports disabled (databook "Disabling DW_apb_i2c"). */
static int controller_disable(designware_controller_t *controller) {
    designware_register_write(controller, IC_ENABLE, 0);
    if (SLEEP_UNTIL(enable_cleared(controller), DISABLE_TIMEOUT_MILLISECONDS)) return 0;
    serial_puts("[I2C] ");
    serial_puts(controller->adapter.device.name);
    serial_puts(": controller does not disable\n");
    return -EIO;
}

static void controller_program(designware_controller_t *controller) {
    controller_disable(controller);
    designware_register_write(controller, IC_SS_SCL_HCNT, controller->standard.high_count);
    designware_register_write(controller, IC_SS_SCL_LCNT, controller->standard.low_count);
    designware_register_write(controller, IC_FS_SCL_HCNT, controller->fast.high_count);
    designware_register_write(controller, IC_FS_SCL_LCNT, controller->fast.low_count);
    if (controller->sda_hold) designware_register_write(controller, IC_SDA_HOLD, controller->sda_hold);
    designware_register_write(controller, IC_TX_TL, controller->transmit_depth / 2);
    designware_register_write(controller, IC_RX_TL, 0);
    designware_register_write(controller, IC_CON, controller->control);
    designware_register_write(controller, IC_INTR_MASK, 0);
    designware_register_read(controller, IC_CLR_INTR);
}

/* Linux i2c_dw_set_sda_hold: the firmware value, else the reset value with at least one receive hold cycle. */
static void sda_hold_choose(designware_controller_t *controller, const designware_timing_t *timing) {
    if (controller->version < IC_SDA_HOLD_MINIMUM_VERSION) {
        controller->sda_hold = 0;
        return;
    }
    uint32_t hold = timing->sda_hold ? timing->sda_hold : designware_register_read(controller, IC_SDA_HOLD);
    if (!(hold & IC_SDA_HOLD_RECEIVE_MASK)) hold |= 1u << IC_SDA_HOLD_RECEIVE_SHIFT;
    controller->sda_hold = hold;
}

int designware_initialize(designware_controller_t *controller) {
    uint32_t type = designware_register_read(controller, IC_COMP_TYPE);
    if (type != IC_COMP_TYPE_VALUE) return -ENODEV;
    uint32_t parameters = designware_register_read(controller, IC_COMP_PARAM_1);
    controller->transmit_depth = ((parameters >> TRANSMIT_DEPTH_SHIFT) & FIFO_DEPTH_FIELD_MASK) + 1;
    controller->receive_depth = ((parameters >> RECEIVE_DEPTH_SHIFT) & FIFO_DEPTH_FIELD_MASK) + 1;
    controller->version = designware_register_read(controller, IC_COMP_VERSION);
    timing_compute(&controller->standard, controller->clock_kilohertz, STANDARD_HOLD_START_NANOSECONDS, STANDARD_LOW_NANOSECONDS);
    timing_compute(&controller->fast, controller->clock_kilohertz, FAST_HOLD_START_NANOSECONDS, FAST_LOW_NANOSECONDS);
    int standard = controller->bus_hertz && controller->bus_hertz <= I2C_STANDARD_MODE_HERTZ;
    sda_hold_choose(controller, standard ? &controller->standard : &controller->fast);
    controller->mode_hertz = standard ? I2C_STANDARD_MODE_HERTZ : I2C_FAST_MODE_HERTZ;
    controller->control = IC_CON_MASTER | IC_CON_SLAVE_DISABLE | IC_CON_RESTART_ENABLE |
                          (standard ? IC_CON_SPEED_STANDARD : IC_CON_SPEED_FAST);
    controller_program(controller);
    return 0;
}

/* Shared, level-triggered lines: an all-ones read means the controller is in reset or gone. */
void designware_interrupt(void *context) {
    designware_controller_t *controller = context;
    if (controller->suspended) return;
    uint32_t status = designware_register_read(controller, IC_INTR_STAT);
    if (status == 0 || status == ALL_ONES) return;
    designware_register_write(controller, IC_INTR_MASK, 0);
    __atomic_store_n(&controller->interrupt_pending, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&controller->interrupt_wait);
}

static int interrupt_arrived(void *context) {
    const designware_controller_t *controller = context;
    return __atomic_load_n(&controller->interrupt_pending, __ATOMIC_ACQUIRE) || controller->stopping;
}

/* Documentation/i2c/fault-codes.rst: no acknowledge of the address is ENXIO, of data EIO, lost arbitration EAGAIN. */
static int abort_error(uint32_t source) {
    if (source & IC_ABRT_ADDRESS_NOACK) return -ENXIO;
    if (source & IC_ABRT_ARBITRATION_LOST) return -EAGAIN;
    return -EIO;
}

static int commands_remain(const transfer_t *transfer) { return transfer->write_message < transfer->count; }

static int reads_remain(const transfer_t *transfer) {
    for (uint32_t index = transfer->read_message; index < transfer->count; index++)
        if (transfer->messages[index].flags & I2C_M_RD) return 1;
    return 0;
}

/* The next message that receives bytes, from read_message on. */
static i2c_message_t *read_target(transfer_t *transfer) {
    while (transfer->read_message < transfer->count) {
        i2c_message_t *message = &transfer->messages[transfer->read_message];
        if ((message->flags & I2C_M_RD) && transfer->read_offset < message->length) return message;
        transfer->read_message++;
        transfer->read_offset = 0;
    }
    return NULL;
}

static void receive_bytes(designware_controller_t *controller, transfer_t *transfer) {
    uint32_t available = designware_register_read(controller, IC_RXFLR);
    while (available--) {
        uint8_t value = (uint8_t)designware_register_read(controller, IC_DATA_CMD);
        i2c_message_t *message = read_target(transfer);
        if (!message || !transfer->outstanding_reads) {
            transfer->error = -EIO;   // a byte nobody asked for
            return;
        }
        message->buffer[transfer->read_offset++] = value;
        transfer->outstanding_reads--;
    }
}

/* RESTART before each message after the first, STOP after the last byte (Linux i2c_dw_xfer_msg). */
static uint32_t next_command(transfer_t *transfer) {
    const i2c_message_t *message = &transfer->messages[transfer->write_message];
    uint32_t command = message->flags & I2C_M_RD ? IC_DATA_CMD_READ : message->buffer[transfer->write_offset];
    if (transfer->write_offset == 0 && transfer->write_message > 0) command |= IC_DATA_CMD_RESTART;
    if (transfer->write_message == transfer->count - 1 && transfer->write_offset == message->length - 1u) command |= IC_DATA_CMD_STOP;
    if (++transfer->write_offset == message->length) {
        transfer->write_message++;
        transfer->write_offset = 0;
    }
    return command;
}

/* Fills the transmit FIFO without asking for more bytes than the receive FIFO holds. */
static void queue_commands(designware_controller_t *controller, transfer_t *transfer) {
    uint32_t free_slots = controller->transmit_depth - designware_register_read(controller, IC_TXFLR);
    while (free_slots && commands_remain(transfer)) {
        int is_read = (transfer->messages[transfer->write_message].flags & I2C_M_RD) != 0;
        if (is_read && transfer->outstanding_reads >= controller->receive_depth) return;
        designware_register_write(controller, IC_DATA_CMD, next_command(transfer));
        transfer->outstanding_reads += (uint32_t)is_read;
        free_slots--;
    }
}

/* Clears exactly the latched causes it saw, so a STOP that arrives meanwhile is not lost. */
static void causes_clear(designware_controller_t *controller, uint32_t status) {
    if (status & IC_INTR_TX_ABRT) designware_register_read(controller, IC_CLR_TX_ABRT);
    if (status & IC_INTR_RX_UNDER) designware_register_read(controller, IC_CLR_RX_UNDER);
    if (status & IC_INTR_RX_OVER) designware_register_read(controller, IC_CLR_RX_OVER);
    if (status & IC_INTR_TX_OVER) designware_register_read(controller, IC_CLR_TX_OVER);
    if (status & IC_INTR_STOP_DET) designware_register_read(controller, IC_CLR_STOP_DET);
}

/* One pass over the raw status; returns 1 once the transfer ended (STOP sent, or an error). */
static int transfer_service(designware_controller_t *controller, transfer_t *transfer) {
    uint32_t status = designware_register_read(controller, IC_RAW_INTR_STAT);
    if (status & IC_INTR_TX_ABRT) transfer->error = abort_error(designware_register_read(controller, IC_TX_ABRT_SOURCE));
    else if (status & IC_INTR_ERRORS) transfer->error = -EIO;
    if (!transfer->error) receive_bytes(controller, transfer);
    if (!transfer->error && commands_remain(transfer)) queue_commands(controller, transfer);
    if (status & IC_INTR_STOP_DET) transfer->stopped = 1;
    causes_clear(controller, status);
    return transfer->error || transfer->stopped;
}

static int transfer_result(const transfer_t *transfer) {
    if (transfer->error) return transfer->error;
    if (commands_remain(transfer) || transfer->outstanding_reads || reads_remain(transfer)) return -EIO;   // STOP came early
    return (int)transfer->count;
}

static uint32_t transfer_mask(const transfer_t *transfer) {
    return IC_INTR_TRANSFER | (commands_remain(transfer) ? IC_INTR_TX_EMPTY : 0);
}

/* After a timeout or a cancel: abort the transfer, then reset and program the controller again. */
static void controller_recover(designware_controller_t *controller, int reprogram) {
    designware_register_write(controller, IC_INTR_MASK, 0);
    if (designware_register_read(controller, IC_ENABLE) & IC_ENABLE_ENABLE) {
        designware_register_write(controller, IC_ENABLE, IC_ENABLE_ENABLE | IC_ENABLE_ABORT);
        SLEEP_UNTIL(!(designware_register_read(controller, IC_ENABLE) & IC_ENABLE_ABORT), ABORT_TIMEOUT_MILLISECONDS);
    }
    controller_disable(controller);
    if (!reprogram) return;
    if (controller->reset) controller->reset(controller);
    controller_program(controller);
}

static void transfer_start(designware_controller_t *controller, const transfer_t *transfer) {
    const i2c_message_t *first = &transfer->messages[0];
    int ten_bit = (first->flags & I2C_M_TEN) != 0;
    controller_disable(controller);
    designware_register_write(controller, IC_CON, (controller->control & ~(uint32_t)IC_CON_TEN_BIT_MASTER) | (ten_bit ? IC_CON_TEN_BIT_MASTER : 0));
    designware_register_write(controller, IC_TAR, first->address | (ten_bit ? IC_TAR_TEN_BIT_MASTER : 0));
    designware_register_read(controller, IC_CLR_INTR);
    designware_register_write(controller, IC_ENABLE, IC_ENABLE_ENABLE);
}

static int transfer_run(designware_controller_t *controller, transfer_t *transfer) {
    uint64_t deadline = tick_count + SLEEP_TICKS_FROM_MILLISECONDS(TRANSFER_TIMEOUT_MILLISECONDS);
    while (!transfer_service(controller, transfer)) {
        __atomic_store_n(&controller->interrupt_pending, 0, __ATOMIC_RELEASE);
        designware_register_write(controller, IC_INTR_MASK, transfer_mask(transfer));
        int arrived = wait_queue_wait_timeout(&controller->interrupt_wait, interrupt_arrived, controller, deadline);
        if (controller->stopping) return -ESHUTDOWN;
        if (!arrived) return -ETIMEDOUT;
    }
    designware_register_write(controller, IC_INTR_MASK, 0);
    designware_register_write(controller, IC_ENABLE, 0);   // Linux disables before it returns, so no late interrupt meets the next transfer
    return transfer_result(transfer);
}

static void timeout_log(const designware_controller_t *controller) {
    serial_puts("[I2C] ");
    serial_puts(controller->adapter.device.name);
    serial_puts(": transfer timed out, controller reset\n");
}

/* The core addresses one target per transfer (IC_TAR changes only while it is disabled). */
static int messages_supported(const i2c_message_t *messages, uint32_t count) {
    for (uint32_t index = 1; index < count; index++)
        if (messages[index].address != messages[0].address || ((messages[index].flags ^ messages[0].flags) & I2C_M_TEN)) return 0;
    return 1;
}

static int bus_idle(const designware_controller_t *controller) {
    return !(designware_register_read(controller, IC_STATUS) & IC_STATUS_ACTIVITY);
}

int designware_transfer(i2c_adapter_t *adapter, i2c_message_t *messages, uint32_t count) {
    designware_controller_t *controller = (designware_controller_t *)adapter;
    if (controller->stopping || controller->suspended) return -ESHUTDOWN;
    if (!messages_supported(messages, count)) return -EINVAL;
    int result = -ETIMEDOUT;
    if (SLEEP_UNTIL(bus_idle(controller), BUS_IDLE_TIMEOUT_MILLISECONDS)) {
        transfer_t transfer = { .messages = messages, .count = count };
        transfer_start(controller, &transfer);
        result = transfer_run(controller, &transfer);
    }
    if (result == -ETIMEDOUT) timeout_log(controller);
    if (result == -ETIMEDOUT || result == -ESHUTDOWN) controller_recover(controller, result == -ETIMEDOUT);
    return result;
}

void designware_stop(designware_controller_t *controller) {
    __atomic_store_n(&controller->stopping, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&controller->interrupt_wait);
    sleep_lock_acquire(&controller->adapter.lock);   // the transfer in flight has ended
    designware_register_write(controller, IC_INTR_MASK, 0);
    controller_disable(controller);
    sleep_lock_release(&controller->adapter.lock);
}

void designware_suspend(designware_controller_t *controller) {
    sleep_lock_acquire(&controller->adapter.lock);
    controller->suspended = 1;
    designware_register_write(controller, IC_INTR_MASK, 0);
    controller_disable(controller);
    sleep_lock_release(&controller->adapter.lock);
}

int designware_resume(designware_controller_t *controller) {
    if (controller->reset) controller->reset(controller);
    if (designware_register_read(controller, IC_COMP_TYPE) != IC_COMP_TYPE_VALUE) return -ENODEV;
    controller_program(controller);
    controller->suspended = 0;
    return 0;
}
