/* kernel/driver_compatibility/linux/device/i2c.c — the Linux I2C core (drivers/i2c/i2c-core-base.c): adapters with bus numbers, transfers under the adapter's bus lock. */
#include <linux/i2c.h>
#include <linux/idr.h>
#include <linux/mutex.h>
#include <linux/completion.h>
#include <linux/errno.h>

static DEFINE_IDA(adapter_numbers);
/* Adapters without their own lock_ops share this one (Linux gives each its own rt_mutex); a transfer may sleep. */
static DEFINE_MUTEX(default_bus_lock);

static void default_lock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    (void)adapter;
    (void)flags;
    mutex_lock(&default_bus_lock);
}

static int default_trylock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    (void)adapter;
    (void)flags;
    return mutex_trylock(&default_bus_lock);
}

static void default_unlock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
    (void)adapter;
    (void)flags;
    mutex_unlock(&default_bus_lock);
}

static const struct i2c_lock_operations default_lock_operations = {
    .lock_bus = default_lock_bus, .trylock_bus = default_trylock_bus, .unlock_bus = default_unlock_bus,
};

/* i2c_del_adapter waits for this, so the driver may free the adapter when it returns. */
static void adapter_release(struct device *device)
{
    complete(&container_of(device, struct i2c_adapter, dev)->dev_released);
}

static const struct device_type adapter_type = { .name = "i2c_adapter", .release = adapter_release };

static int adapter_register(struct i2c_adapter *adapter, int number)
{
    if (!adapter->algo || !adapter->name[0])
        return -EINVAL;
    adapter->nr = number;
    if (!adapter->lock_ops)
        adapter->lock_ops = &default_lock_operations;
    if (!adapter->timeout)
        adapter->timeout = HZ;
    init_completion(&adapter->dev_released);
    adapter->dev.type = &adapter_type;
    device_initialize(&adapter->dev);
    int error = dev_set_name(&adapter->dev, "i2c-%d", number);
    if (!error)
        error = device_add(&adapter->dev);
    if (error) {
        put_device(&adapter->dev);
        ida_free(&adapter_numbers, number);
    }
    return error;
}

int i2c_add_adapter(struct i2c_adapter *adapter)
{
    int number = ida_alloc(&adapter_numbers, GFP_KERNEL);
    return number < 0 ? number : adapter_register(adapter, number);
}

int i2c_add_numbered_adapter(struct i2c_adapter *adapter)
{
    if (adapter->nr == -1)
        return i2c_add_adapter(adapter);
    int number = ida_alloc_range(&adapter_numbers, adapter->nr, adapter->nr, GFP_KERNEL);
    return number < 0 ? (number == -ENOSPC ? -EBUSY : number) : adapter_register(adapter, number);
}

void i2c_del_adapter(struct i2c_adapter *adapter)
{
    int number = adapter->nr;
    device_unregister(&adapter->dev);
    wait_for_completion(&adapter->dev_released);
    ida_free(&adapter_numbers, number);
}

int i2c_transfer(struct i2c_adapter *adapter, struct i2c_msg *messages, int count)
{
    if (!adapter->algo || !adapter->algo->xfer)
        return -EOPNOTSUPP;
    int attempts = adapter->retries + 1;
    int result = -EAGAIN;
    i2c_lock_bus(adapter, I2C_LOCK_SEGMENT);
    while (attempts-- && result == -EAGAIN)
        result = adapter->algo->xfer(adapter, messages, count);
    i2c_unlock_bus(adapter, I2C_LOCK_SEGMENT);
    return result;
}
