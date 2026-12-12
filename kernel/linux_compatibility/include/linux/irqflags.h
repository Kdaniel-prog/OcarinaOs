/* linux/irqflags.h — local CPU interrupt flag control. */
#pragma once

#define X86_EFLAGS_IF 0x200UL

static inline unsigned long arch_local_save_flags(void)
{
    unsigned long flags;
    __asm__ __volatile__("pushfq; popq %0" : "=r"(flags) : : "memory");
    return flags;
}

#define local_irq_disable()       __asm__ __volatile__("cli" : : : "memory")
#define local_irq_enable()        __asm__ __volatile__("sti" : : : "memory")
#define local_save_flags(flags)   do { (flags) = arch_local_save_flags(); } while (0)
#define local_irq_save(flags)     do { (flags) = arch_local_save_flags(); local_irq_disable(); } while (0)
#define local_irq_restore(flags)  do { if ((flags) & X86_EFLAGS_IF) local_irq_enable(); } while (0)
#define irqs_disabled()           (!(arch_local_save_flags() & X86_EFLAGS_IF))
