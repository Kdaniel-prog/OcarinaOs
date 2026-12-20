/* kernel/driver_compatibility/linux/runtime/scheduling.c — tasks, wait queues, completions, mutexes and rwsems over OcarinaOs threads (see docs/drivers/linux-driver-compatibility.md). */
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/wait.h>
#include <linux/swait.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/ww_mutex.h>
#include <linux/rwsem.h>
#include <linux/semaphore.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/bug.h>
#include <linux/cpuhotplug.h>
#include <linux/bottom_half.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"
#include "driver_compatibility/linux/device_bridge.h"
#include "driver_compatibility/linux/system_call/user_access.h"
#include <linux/pid.h>
#include <linux/sched/signal.h>

#define RWSEM_WRITER_HOLDS (-1L)

/* Linux's x86 per-CPU "current"; with CONFIG_SMP=n it is a plain variable the Linux lock owner sets. */
DEFINE_PER_CPU_CACHE_HOT(struct task_struct *, current_task);
DEFINE_PER_CPU_CACHE_HOT(int, __preempt_count);
struct cpumask __cpu_possible_mask = { CPU_BITS_CPU0 };
struct cpumask __cpu_online_mask = { CPU_BITS_CPU0 };

struct shim_task {
    struct task_struct task;
    void              *kernel_thread;
    void             (*entry)(void *argument);
    void              *argument;
    bool               temporary;    /* made by linux_compatibility_call_enter for a thread passing through */
    bool               call_locked;  /* the outermost call took the Linux lock, so its leave drops it */
    unsigned int       call_depth;
};

static struct shim_task *spare_task;   /* the Linux lock serializes every use */

/* Kernel threads share one signal_struct; its NULL thread-group pid reads as "no peer pid" (SO_PEERCRED). */
static struct signal_struct shared_signal;

/* A sleeper on a mutex, rwsem or completion; the Linux lock makes check-then-sleep atomic. */
struct shim_waiter {
    struct list_head    entry;
    struct task_struct *task;
};

static struct shim_task *shim_task_of(struct task_struct *task)
{
    return container_of(task, struct shim_task, task);
}

static void task_finish(struct shim_task *shim)
{
    this_cpu_write(current_task, NULL);
    linux_compatibility_thread_set_task(NULL);
    kfree(shim);
    linux_compatibility_lock_release();
}

/* Entry of every shim thread (called by the bridge's thread trampoline). */
void linux_compatibility_task_main(void *argument)
{
    struct shim_task *shim = argument;
    linux_compatibility_lock_acquire();
    this_cpu_write(current_task, &shim->task);
    shim->entry(shim->argument);
    task_finish(shim);
}

void linux_compatibility_task_exit(void)
{
    task_finish(shim_task_of(current));
    linux_compatibility_thread_exit();
}

/* A kernel thread that calls into Linux code (the network thread transmitting) gets a task of its own on first entry. */
static struct task_struct *foreign_task_adopt(void)
{
    struct shim_task *shim = kzalloc(sizeof(*shim), GFP_ATOMIC);
    if (!shim)
        return NULL;
    shim->task.__state = TASK_RUNNING;
    shim->task.signal = &shared_signal;
    shim->kernel_thread = linux_compatibility_thread_current();
    strscpy(shim->task.comm, "kernel", sizeof(shim->task.comm));
    linux_compatibility_thread_set_task(&shim->task);
    return &shim->task;
}

struct task_struct *linux_compatibility_current_refresh(void)
{
    struct task_struct *task = linux_compatibility_thread_task();
    if (!task)
        task = foreign_task_adopt();
    this_cpu_write(current_task, task);
    return task;
}

void put_pid(struct pid *pid)
{
    if (pid && refcount_dec_and_test(&pid->count))
        kfree(pid);
}

pid_t __task_pid_nr_ns(struct task_struct *task, enum pid_type type, struct pid_namespace *namespace)
{
    (void)namespace;
    return type == PIDTYPE_PID ? task->pid : task->tgid;
}

/* A user thread passing through runs as its process: its pid, and the struct pid DRM keeps for each client. */
static bool temporary_task_identify(struct task_struct *task)
{
    int process_id = linux_compatibility_process_id();
    if (task->signal == &shared_signal)
        task->signal = kzalloc(sizeof(*task->signal), GFP_ATOMIC);
    if (!task->signal)
        return false;
    struct pid *process = task->signal->pids[PIDTYPE_TGID];
    if (!process || pid_nr(process) != process_id) {
        put_pid(process);
        process = kzalloc(struct_size(process, numbers, 1), GFP_ATOMIC);
        task->signal->pids[PIDTYPE_TGID] = process;
        if (!process)
            return false;
        refcount_set(&process->count, 1);
        process->numbers[0].nr = process_id;
    }
    task->pid = task->tgid = process_id;
    return true;
}

static void temporary_task_free(struct shim_task *shim)
{
    if (shim->task.signal != &shared_signal) {
        if (shim->task.signal)
            put_pid(shim->task.signal->pids[PIDTYPE_TGID]);
        kfree(shim->task.signal);
    }
    kfree(shim);
}

/* A temporary task for a thread passing through; the one spare is reused, so a user thread's transmit allocates nothing. */
static struct task_struct *temporary_task_take(void)
{
    struct shim_task *shim = spare_task;
    if (shim) {
        spare_task = NULL;
        shim->kernel_thread = linux_compatibility_thread_current();
        linux_compatibility_thread_set_task(&shim->task);
    } else {
        struct task_struct *task = foreign_task_adopt();
        if (!task)
            return NULL;
        shim = shim_task_of(task);
        shim->temporary = true;
    }
    if (temporary_task_identify(&shim->task))
        return &shim->task;
    linux_compatibility_thread_set_task(NULL);
    temporary_task_free(shim);
    return NULL;
}

/* The caller holds the Linux lock, which it took itself when locked is set; that is dropped again when no task can be found. */
static struct task_struct *call_enter_locked(bool locked)
{
    struct task_struct *task = linux_compatibility_thread_task();
    if (!task)
        task = temporary_task_take();
    if (!task) {
        if (locked)
            linux_compatibility_lock_release();
        return NULL;
    }
    if (!shim_task_of(task)->call_depth++)
        shim_task_of(task)->call_locked = locked;
    this_cpu_write(current_task, task);
    linux_compatibility_signal_refresh();
    return task;
}

/* Takes the Linux lock unless the thread already runs Linux code (a shim thread, or a nested call). */
struct task_struct *linux_compatibility_call_enter(void)
{
    bool locked = !linux_compatibility_lock_held();
    if (locked)
        linux_compatibility_lock_acquire();
    return call_enter_locked(locked);
}

struct task_struct *linux_compatibility_call_try_enter(void)
{
    if (linux_compatibility_lock_held())
        return call_enter_locked(false);
    return linux_compatibility_lock_try_acquire() ? call_enter_locked(true) : NULL;
}

static void temporary_task_return(struct shim_task *shim)
{
    this_cpu_write(current_task, NULL);
    linux_compatibility_thread_set_task(NULL);
    shim->task.__state = TASK_RUNNING;
    if (spare_task)
        temporary_task_free(shim);
    else
        spare_task = shim;
}

void linux_compatibility_call_leave(struct task_struct *task)
{
    struct shim_task *shim = shim_task_of(task);
    if (--shim->call_depth)
        return;
    bool locked = shim->call_locked;
    if (shim->temporary)
        temporary_task_return(shim);
    if (locked)
        linux_compatibility_lock_release();
}

void linux_compatibility_set_current_state(unsigned int state)
{
    WRITE_ONCE(current->__state, state);
    mb();   // CONFIG_SMP=n makes smp_store_mb a compiler barrier, but the waker may run on another CPU
}

struct task_struct *linux_compatibility_task_start(void (*entry)(void *argument), void *argument, const char *name)
{
    struct shim_task *shim = kzalloc(sizeof(*shim), GFP_KERNEL);
    if (!shim)
        return NULL;
    shim->task.__state = TASK_RUNNING;
    shim->task.signal = &shared_signal;
    shim->entry = entry;
    shim->argument = argument;
    strscpy(shim->task.comm, name, sizeof(shim->task.comm));
    shim->kernel_thread = linux_compatibility_thread_start(shim);
    if (!shim->kernel_thread) {
        kfree(shim);
        return NULL;
    }
    return &shim->task;
}

/* Gives up the Linux lock until woken or until monotonic nanosecond wake_time (0 = none); "current" is ours again afterwards. */
static void task_block(u64 wake_time)
{
    WARN_ONCE(preempt_count(), "BUG: scheduling while atomic: %s/0x%08x\n", current->comm, preempt_count());
    bool interruptible = READ_ONCE(current->__state) & TASK_INTERRUPTIBLE;
    linux_compatibility_lock_release();
    if (interruptible)
        linux_compatibility_thread_block_interruptible(wake_time);
    else
        linux_compatibility_thread_block(wake_time);
    linux_compatibility_lock_acquire();
    linux_compatibility_current_refresh();
    linux_compatibility_signal_refresh();
}

static void task_yield(void)
{
    linux_compatibility_lock_release();
    linux_compatibility_thread_yield();
    linux_compatibility_lock_acquire();
    linux_compatibility_current_refresh();
}

void schedule(void)
{
    if (READ_ONCE(current->__state) == TASK_RUNNING)
        task_yield();
    else
        task_block(0);
}

long schedule_timeout(long timeout)
{
    if (timeout == MAX_SCHEDULE_TIMEOUT) {
        schedule();
        return timeout;
    }
    unsigned long expires = jiffies + timeout;
    linux_compatibility_schedule_until((u64)expires * TICK_NSEC);
    long remaining = (long)(expires - jiffies);
    return remaining < 0 ? 0 : remaining;
}

void linux_compatibility_schedule_until(u64 deadline)
{
    if (READ_ONCE(current->__state) == TASK_RUNNING)
        task_yield();
    else
        task_block(deadline);
    __set_current_state(TASK_RUNNING);
}

long schedule_timeout_uninterruptible(long timeout)
{
    __set_current_state(TASK_UNINTERRUPTIBLE);
    return schedule_timeout(timeout);
}

long schedule_timeout_interruptible(long timeout)
{
    __set_current_state(TASK_INTERRUPTIBLE);
    return schedule_timeout(timeout);
}

/* Always wakes the thread: a sleeper may still look RUNNING to another CPU, and the scheduler keeps the wake permit. */
int wake_up_process(struct task_struct *task)
{
    int was_sleeping = READ_ONCE(task->__state) != TASK_RUNNING;
    WRITE_ONCE(task->__state, TASK_RUNNING);
    linux_compatibility_thread_wake(shim_task_of(task)->kernel_thread);
    return was_sleeping;
}

int wake_up_state(struct task_struct *task, unsigned int state)
{
    unsigned int previous = READ_ONCE(task->__state);
    while (previous & state) {
        if (try_cmpxchg(&task->__state, &previous, TASK_RUNNING)) {
            linux_compatibility_thread_wake(shim_task_of(task)->kernel_thread);
            return 1;
        }
    }
    return 0;
}

void set_user_nice(struct task_struct *task, long nice)
{
    linux_compatibility_thread_set_nice(shim_task_of(task)->kernel_thread, (int)nice);
}

/* EEVDF has no real-time classes: the strongest fair weight is the nearest to SCHED_FIFO. */
void sched_set_fifo_low(struct task_struct *task)
{
    linux_compatibility_thread_set_nice(shim_task_of(task)->kernel_thread, MIN_NICE);
}

void sched_set_fifo(struct task_struct *task)
{
    sched_set_fifo_low(task);
}

int overflowuid = DEFAULT_OVERFLOWUID;

/* Only drm_file_err asks, for a client's name; processes are no Linux tasks, so it prints none. */
struct task_struct *pid_task(struct pid *pid, enum pid_type type)
{
    (void)pid;
    (void)type;
    return NULL;
}

/* Softirqs run in their own threads here, so re-enabling bottom halves has nothing to run. */
void __local_bh_enable_ip(unsigned long instruction_pointer, unsigned int count)
{
    (void)instruction_pointer;
    __preempt_count_sub(count);
}

/* Linux code sees one CPU that never goes away, so there is nothing to call back. */
int __cpuhp_setup_state(enum cpuhp_state state, const char *name, bool invoke, int (*startup)(unsigned int cpu),
                        int (*teardown)(unsigned int cpu), bool multi_instance)
{
    (void)name;
    (void)teardown;
    (void)multi_instance;
    int error = invoke && startup ? startup(0) : 0;
    return error ? error : (state == CPUHP_AP_ONLINE_DYN ? CPUHP_AP_ONLINE_DYN : 0);
}

int __cond_resched(void)
{
    task_yield();
    return 1;
}

void yield(void)
{
    task_yield();
}

void msleep(unsigned int milliseconds)
{
    long timeout = (long)msecs_to_jiffies(milliseconds) + 1;
    while (timeout)
        timeout = schedule_timeout_uninterruptible(timeout);
}

void usleep_range_state(unsigned long minimum_microseconds, unsigned long maximum_microseconds, unsigned int state)
{
    (void)maximum_microseconds;
    long timeout = (long)usecs_to_jiffies(minimum_microseconds) + 1;
    while (timeout) {
        __set_current_state(state);
        timeout = schedule_timeout(timeout);
    }
}

static void shim_waiters_wake_all(struct list_head *waiters)
{
    struct shim_waiter *waiter;
    list_for_each_entry(waiter, waiters, entry)
        wake_up_process(waiter->task);
}

static void shim_waiters_wake_first(struct list_head *waiters)
{
    struct shim_waiter *waiter = list_first_entry_or_null(waiters, struct shim_waiter, entry);
    if (waiter)
        wake_up_process(waiter->task);
}

/* Sleeps until try_take succeeds; returns early with false once a timeout of 'timeout' jiffies has passed. */
static bool shim_wait(struct list_head *waiters, bool (*try_take)(void *object), void *object, long timeout)
{
    struct shim_waiter waiter = { .task = current };
    while (!try_take(object)) {
        if (timeout == 0)
            return false;
        list_add_tail(&waiter.entry, waiters);
        linux_compatibility_set_current_state(TASK_UNINTERRUPTIBLE);
        timeout = schedule_timeout(timeout);
        list_del(&waiter.entry);
    }
    return true;
}

void __init_waitqueue_head(struct wait_queue_head *head, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    spin_lock_init(&head->lock);
    INIT_LIST_HEAD(&head->head);
}

int default_wake_function(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key)
{
    (void)flags;
    (void)key;
    struct task_struct *task = entry->private;
    if (!(READ_ONCE(task->__state) & mode))
        return 0;
    return wake_up_process(task);
}

int autoremove_wake_function(struct wait_queue_entry *entry, unsigned int mode, int sync, void *key)
{
    int woken = default_wake_function(entry, mode, sync, key);
    if (woken)
        list_del_init(&entry->entry);
    return woken;
}

void init_wait_entry(struct wait_queue_entry *entry, int flags)
{
    entry->flags = flags;
    entry->private = current;
    entry->func = autoremove_wake_function;
    INIT_LIST_HEAD(&entry->entry);
}

static void wait_queue_insert(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    if (entry->flags & WQ_FLAG_EXCLUSIVE)
        list_add_tail(&entry->entry, &head->head);
    else
        list_add(&entry->entry, &head->head);
}

void add_wait_queue(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    entry->flags &= ~WQ_FLAG_EXCLUSIVE;
    wait_queue_insert(head, entry);
}

void add_wait_queue_exclusive(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    entry->flags |= WQ_FLAG_EXCLUSIVE;
    wait_queue_insert(head, entry);
}

void remove_wait_queue(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    (void)head;
    list_del_init(&entry->entry);
}

long prepare_to_wait_event(struct wait_queue_head *head, struct wait_queue_entry *entry, int state)
{
    if (list_empty(&entry->entry))
        wait_queue_insert(head, entry);
    set_current_state(state);
    return 0;
}

void prepare_to_wait(struct wait_queue_head *head, struct wait_queue_entry *entry, int state)
{
    entry->flags &= ~WQ_FLAG_EXCLUSIVE;
    prepare_to_wait_event(head, entry, state);
}

bool prepare_to_wait_exclusive(struct wait_queue_head *head, struct wait_queue_entry *entry, int state)
{
    bool was_empty = list_empty(&head->head);
    entry->flags |= WQ_FLAG_EXCLUSIVE;
    prepare_to_wait_event(head, entry, state);
    return was_empty;
}

void finish_wait(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    (void)head;
    __set_current_state(TASK_RUNNING);
    list_del_init(&entry->entry);
}

int __wake_up(struct wait_queue_head *head, unsigned int mode, int exclusive_count, void *key)
{
    struct wait_queue_entry *entry, *next;
    int remaining = exclusive_count;
    list_for_each_entry_safe(entry, next, &head->head, entry) {
        unsigned int entry_flags = entry->flags;
        int woken = entry->func(entry, mode, 0, key);
        if (woken < 0)
            break;
        if (woken && (entry_flags & WQ_FLAG_EXCLUSIVE) && !--remaining)
            break;
    }
    return exclusive_count - remaining;
}

void __wake_up_locked_key(struct wait_queue_head *head, unsigned int mode, void *key)
{
    __wake_up(head, mode, 1, key);
}

void __init_swait_queue_head(struct swait_queue_head *head, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    raw_spin_lock_init(&head->lock);
    INIT_LIST_HEAD(&head->task_list);
}

static bool completion_consume(void *object)
{
    struct completion *completion = object;
    if (!completion->done)
        return false;
    if (completion->done != UINT_MAX)
        completion->done--;
    return true;
}

void complete(struct completion *completion)
{
    if (completion->done != UINT_MAX)
        completion->done++;
    shim_waiters_wake_first(&completion->wait.task_list);
}

void complete_all(struct completion *completion)
{
    completion->done = UINT_MAX;
    shim_waiters_wake_all(&completion->wait.task_list);
}

void wait_for_completion(struct completion *completion)
{
    shim_wait(&completion->wait.task_list, completion_consume, completion, MAX_SCHEDULE_TIMEOUT);
}

/* Shim threads never receive signals, so the killable and interruptible waits cannot be interrupted. */
int wait_for_completion_killable(struct completion *completion)
{
    wait_for_completion(completion);
    return 0;
}

int wait_for_completion_interruptible(struct completion *completion)
{
    wait_for_completion(completion);
    return 0;
}

unsigned long wait_for_completion_timeout(struct completion *completion, unsigned long timeout)
{
    unsigned long expires = jiffies + timeout;
    if (!shim_wait(&completion->wait.task_list, completion_consume, completion, (long)timeout))
        return 0;
    return max(1L, (long)(expires - jiffies));
}

long wait_for_completion_interruptible_timeout(struct completion *completion, unsigned long timeout)
{
    return (long)wait_for_completion_timeout(completion, timeout);
}

bool try_wait_for_completion(struct completion *completion)
{
    return completion_consume(completion);
}

bool completion_done(struct completion *completion)
{
    return READ_ONCE(completion->done) != 0;
}

void __mutex_init(struct mutex *lock, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    atomic_long_set(&lock->owner, 0);
    raw_spin_lock_init(&lock->wait_lock);
    INIT_LIST_HEAD(&lock->wait_list);
}

int mutex_trylock(struct mutex *lock)
{
    if (atomic_long_read(&lock->owner))
        return 0;
    atomic_long_set(&lock->owner, (long)current);
    return 1;
}

static bool mutex_try_take(void *object)
{
    return mutex_trylock(object);
}

void mutex_lock(struct mutex *lock)
{
    shim_wait(&lock->wait_list, mutex_try_take, lock, MAX_SCHEDULE_TIMEOUT);
}

int mutex_lock_interruptible(struct mutex *lock)
{
    mutex_lock(lock);
    return 0;
}

int mutex_lock_killable(struct mutex *lock)
{
    mutex_lock(lock);
    return 0;
}

void mutex_unlock(struct mutex *lock)
{
    atomic_long_set(&lock->owner, 0);
    shim_waiters_wake_first(&lock->wait_list);
}

/* kernel/locking/mutex.c: true, with the lock held, when the count dropped to zero. */
int atomic_dec_and_mutex_lock(atomic_t *count, struct mutex *lock)
{
    if (atomic_add_unless(count, -1, 1))
        return 0;
    mutex_lock(lock);
    if (atomic_dec_and_test(count))
        return 1;
    mutex_unlock(lock);
    return 0;
}

/* Buffer reservation locks serialize on the same Linux lock as mutex_trylock and shim_wait. */
int ww_mutex_trylock(struct ww_mutex *lock, struct ww_acquire_ctx *context)
{
    if (!mutex_trylock(&lock->base))
        return 0;
    lock->ctx = context;
    if (context)
        context->acquired++;
    return 1;
}

struct reservation_wait {
    struct ww_mutex *lock;
    struct ww_acquire_ctx *context;
    int result;
};

static bool reservation_take(void *argument)
{
    struct reservation_wait *wait = argument;
    struct ww_acquire_ctx *context = wait->context;
    struct ww_acquire_ctx *owner = wait->lock->ctx;
    if (context && context == owner) {
        wait->result = -EALREADY;
        return true;
    }
    if (ww_mutex_trylock(wait->lock, context))
        return true;
    if (!context || !context->acquired)
        return false;
    bool younger = owner && (long)(context->stamp - owner->stamp) > 0;
    if (context->wounded || (context->is_wait_die && younger)) {
        wait->result = -EDEADLK;
        return true;
    }
    if (!context->is_wait_die && owner && !younger) {
        owner->wounded = 1;
        wake_up_process(owner->task);
    }
    return false;
}

int ww_mutex_lock(struct ww_mutex *lock, struct ww_acquire_ctx *context)
{
    struct reservation_wait wait = { .lock = lock, .context = context };
    if (context && !context->acquired)
        context->wounded = 0;
    shim_wait(&lock->base.wait_list, reservation_take, &wait, MAX_SCHEDULE_TIMEOUT);
    return wait.result;
}

int ww_mutex_lock_interruptible(struct ww_mutex *lock, struct ww_acquire_ctx *context)
{
    return ww_mutex_lock(lock, context);
}

void ww_mutex_unlock(struct ww_mutex *lock)
{
    if (lock->ctx)
        lock->ctx->acquired--;
    lock->ctx = NULL;
    atomic_long_set(&lock->base.owner, 0);
    shim_waiters_wake_all(&lock->base.wait_list);
}

bool mutex_is_locked(struct mutex *lock)
{
    return atomic_long_read(&lock->owner) != 0;
}

void __init_rwsem(struct rw_semaphore *semaphore, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    atomic_long_set(&semaphore->count, 0);
    atomic_long_set(&semaphore->owner, 0);
    raw_spin_lock_init(&semaphore->wait_lock);
    INIT_LIST_HEAD(&semaphore->wait_list);
}

int down_read_trylock(struct rw_semaphore *semaphore)
{
    if (atomic_long_read(&semaphore->count) < 0)
        return 0;
    atomic_long_inc(&semaphore->count);
    return 1;
}

int down_write_trylock(struct rw_semaphore *semaphore)
{
    if (atomic_long_read(&semaphore->count) != 0)
        return 0;
    atomic_long_set(&semaphore->count, RWSEM_WRITER_HOLDS);
    atomic_long_set(&semaphore->owner, (long)current);
    return 1;
}

static bool rwsem_try_read(void *object)
{
    return down_read_trylock(object);
}

static bool rwsem_try_write(void *object)
{
    return down_write_trylock(object);
}

void down_read(struct rw_semaphore *semaphore)
{
    shim_wait(&semaphore->wait_list, rwsem_try_read, semaphore, MAX_SCHEDULE_TIMEOUT);
}

void down_write(struct rw_semaphore *semaphore)
{
    shim_wait(&semaphore->wait_list, rwsem_try_write, semaphore, MAX_SCHEDULE_TIMEOUT);
}

void up_read(struct rw_semaphore *semaphore)
{
    if (atomic_long_dec_return(&semaphore->count) == 0)
        shim_waiters_wake_all(&semaphore->wait_list);
}

void up_write(struct rw_semaphore *semaphore)
{
    atomic_long_set(&semaphore->owner, 0);
    atomic_long_set(&semaphore->count, 0);
    shim_waiters_wake_all(&semaphore->wait_list);
}

void downgrade_write(struct rw_semaphore *semaphore)
{
    atomic_long_set(&semaphore->owner, 0);
    atomic_long_set(&semaphore->count, 1);
    shim_waiters_wake_all(&semaphore->wait_list);
}

/* ── Counting semaphores (hid-core's driver_input_lock) ───────────────────────────────────────────── */

static bool semaphore_try_take(void *object)
{
    struct semaphore *semaphore = object;
    if (!semaphore->count)
        return false;
    semaphore->count--;
    return true;
}

int down_trylock(struct semaphore *semaphore)
{
    return !semaphore_try_take(semaphore);
}

void down(struct semaphore *semaphore)
{
    shim_wait(&semaphore->wait_list, semaphore_try_take, semaphore, MAX_SCHEDULE_TIMEOUT);
}

int down_interruptible(struct semaphore *semaphore)
{
    down(semaphore);
    return 0;
}

void up(struct semaphore *semaphore)
{
    semaphore->count++;
    shim_waiters_wake_first(&semaphore->wait_list);
}
