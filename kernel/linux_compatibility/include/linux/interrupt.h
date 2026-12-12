/* linux/interrupt.h — interrupt handler registration (see docs/drivers/linux-driver-compatibility.md, "Interrupts"). */
#pragma once
#include <linux/types.h>
#include <linux/irqreturn.h>
#include <linux/cpumask.h>
#include <linux/compiler_types.h>

#define IRQF_SHARED     0x00000080
#define IRQF_ONESHOT    0x00002000
#define IRQF_NO_SUSPEND 0x00004000
#define IRQF_NO_THREAD  0x00010000

typedef irqreturn_t (*irq_handler_t)(int irq, void *dev_id);

struct irq_affinity {
    unsigned int pre_vectors;
    unsigned int post_vectors;
    unsigned int nr_sets;
    unsigned int set_size[4];
    void (*calc_sets)(struct irq_affinity *affinity, unsigned int vector_count);
    void *priv;
};

int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_function,
                         unsigned long flags, const char *name, void *dev_id);
const void *free_irq(unsigned int irq, void *dev_id);
void disable_irq(unsigned int irq);
void disable_irq_nosync(unsigned int irq);
void enable_irq(unsigned int irq);
void synchronize_irq(unsigned int irq);

static inline int request_irq(unsigned int irq, irq_handler_t handler, unsigned long flags,
                              const char *name, void *dev_id)
{
    return request_threaded_irq(irq, handler, NULL, flags, name, dev_id);
}

static inline int irq_set_affinity_hint(unsigned int irq, const struct cpumask *mask)
{
    (void)irq;
    (void)mask;
    return 0;
}

#define irq_update_affinity_hint(irq, mask)   irq_set_affinity_hint(irq, mask)
#define irq_set_affinity_and_hint(irq, mask)  irq_set_affinity_hint(irq, mask)
