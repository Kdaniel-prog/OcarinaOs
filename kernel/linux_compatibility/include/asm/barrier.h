/* asm/barrier.h — x86_64 memory barriers (x86 is cache-coherent for DMA). */
#pragma once
#include <linux/compiler_types.h>

#define mb()      __asm__ __volatile__("mfence" : : : "memory")
#define rmb()     __asm__ __volatile__("lfence" : : : "memory")
#define wmb()     __asm__ __volatile__("sfence" : : : "memory")
#define dma_rmb() barrier()
#define dma_wmb() barrier()
#define smp_mb()  __asm__ __volatile__("lock; addl $0,-4(%%rsp)" : : : "memory", "cc")
#define smp_rmb() barrier()
#define smp_wmb() barrier()
#define smp_mb__before_atomic() barrier()
#define smp_mb__after_atomic()  barrier()
#define smp_store_mb(variable, value) do { WRITE_ONCE(variable, value); smp_mb(); } while (0)
#define smp_store_release(pointer, value) do { barrier(); WRITE_ONCE(*(pointer), value); } while (0)
#define smp_load_acquire(pointer) ({ typeof(*(pointer)) __acquired = READ_ONCE(*(pointer)); barrier(); __acquired; })
#define virt_mb()  smp_mb()
#define virt_rmb() smp_rmb()
#define virt_wmb() smp_wmb()
#define virt_store_mb(variable, value) smp_store_mb(variable, value)
