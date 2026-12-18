/* kernel/drivers/i2c/controllers/designware.h — Synopsys DesignWare I2C master core, shared by the Intel LPSS glue (see docs/drivers/i2c.md). */
#pragma once
#include "drivers/i2c/i2c.h"

/* SCL high and low periods in controller clock cycles (IC_*_SCL_HCNT/LCNT), plus the SDA hold time. */
typedef struct {
    uint16_t high_count;
    uint16_t low_count;
    uint32_t sda_hold;
} designware_timing_t;

typedef struct designware_controller {
    i2c_adapter_t        adapter;           /* first member: the adapter is the controller */
    volatile uint8_t    *registers;
    uint32_t             clock_kilohertz;   /* input clock, for timings the firmware does not give */
    uint32_t             bus_hertz;         /* slowest client's speed, 0 = fast mode */
    designware_timing_t  standard;          /* firmware values (SSCN, FMCN); zero = computed */
    designware_timing_t  fast;
    /* Platform reset (Intel LPSS private registers); NULL when the controller has none. */
    void               (*reset)(struct designware_controller *controller);
    /* Filled by designware_initialize */
    uint32_t             transmit_depth;
    uint32_t             receive_depth;
    uint32_t             version;
    uint32_t             control;           /* IC_CON */
    uint32_t             mode_hertz;        /* standard (100 kHz) or fast (400 kHz) mode */
    uint32_t             sda_hold;          /* IC_SDA_HOLD, 0 = not supported */
    wait_queue_t         interrupt_wait;
    volatile uint32_t    interrupt_pending;
    volatile uint32_t    stopping;          /* removal or power-off: transfers end with -ESHUTDOWN */
    volatile uint32_t    suspended;
} designware_controller_t;

/* Register access, defined by the platform glue (MMIO); the host test replaces it with a model. */
uint32_t designware_register_read(const designware_controller_t *controller, uint32_t offset);
void     designware_register_write(const designware_controller_t *controller, uint32_t offset, uint32_t value);

/* Checks the component type and programs the controller as a master; -ENODEV when no DesignWare core answers. */
int  designware_initialize(designware_controller_t *controller);
/* Interrupt context: masks the controller and wakes the transfer thread; ignores interrupts of other devices on the line. */
void designware_interrupt(void *context);
/* The adapter's transfer function (adapter lock held). */
int  designware_transfer(i2c_adapter_t *adapter, i2c_message_t *messages, uint32_t count);
/* Ends the transfer in flight with -ESHUTDOWN, waits for it and disables the controller for good. */
void designware_stop(designware_controller_t *controller);
/* Waits for the transfer in flight, then disables the controller; transfers fail with -ESHUTDOWN until resume. */
void designware_suspend(designware_controller_t *controller);
/* Resets (if the platform can) and programs the controller again. */
int  designware_resume(designware_controller_t *controller);

/* intel_lpss.c: registers the Intel LPSS PCI and ACPI drivers; after i2c_initialize(). */
void intel_lpss_initialize(void);
