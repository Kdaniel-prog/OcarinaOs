/* linux/lockdep.h — lock dependency checking is not available: assertions compile away. */
#pragma once

struct lock_class_key { };

#define lockdep_assert_held(lock)          do { (void)(lock); } while (0)
#define lockdep_assert_held_once(lock)     do { (void)(lock); } while (0)
#define lockdep_assert_held_write(lock)    do { (void)(lock); } while (0)
#define lockdep_assert_held_read(lock)     do { (void)(lock); } while (0)
#define lockdep_assert_not_held(lock)      do { (void)(lock); } while (0)
#define lockdep_set_class(lock, key)       do { (void)(lock); (void)(key); } while (0)
#define lockdep_assert_irqs_disabled()     do { } while (0)
#define might_lock(lock)                   do { (void)(lock); } while (0)
