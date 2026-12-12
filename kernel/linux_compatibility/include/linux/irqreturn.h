/* linux/irqreturn.h — interrupt handler results. */
#pragma once

enum irqreturn {
    IRQ_NONE        = 0,
    IRQ_HANDLED     = 1 << 0,
    IRQ_WAKE_THREAD = 1 << 1,
};

typedef enum irqreturn irqreturn_t;
#define IRQ_RETVAL(handled) ((handled) ? IRQ_HANDLED : IRQ_NONE)
