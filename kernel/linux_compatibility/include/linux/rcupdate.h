/* linux/rcupdate.h — RCU for a non-preemptive kernel: readers never sleep, so a grace period has passed whenever a writer runs. */
#pragma once
#include <linux/compiler_types.h>
#include <asm/barrier.h>

#define rcu_read_lock()                      do { } while (0)
#define rcu_read_unlock()                    do { } while (0)
#define rcu_dereference(pointer)             READ_ONCE(pointer)
#define rcu_dereference_protected(pointer, condition) (pointer)
#define rcu_access_pointer(pointer)          READ_ONCE(pointer)
#define rcu_assign_pointer(pointer, value)   smp_store_release(&(pointer), value)
#define RCU_INIT_POINTER(pointer, value)     WRITE_ONCE(pointer, value)
#define synchronize_rcu()                    barrier()
