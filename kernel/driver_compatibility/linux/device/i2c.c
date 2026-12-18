/* kernel/driver_compatibility/linux/device/i2c.c — the Linux I2C core's transfer entry (drivers/i2c/i2c-core-base.c), used by DRM to read EDID over DDC. */
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/errno.h>

/* One lock for every adapter: a transfer may sleep, which lets other Linux code run (i2c_lock_bus in Linux). */
static DEFINE_MUTEX(transfer_lock);

int i2c_transfer(struct i2c_adapter *adapter, struct i2c_msg *messages, int count)
{
    if (!adapter->algo || !adapter->algo->master_xfer)
        return -EOPNOTSUPP;
    int attempts = adapter->retries + 1;
    int result = -EAGAIN;
    mutex_lock(&transfer_lock);
    while (attempts-- && result == -EAGAIN)
        result = adapter->algo->master_xfer(adapter, messages, count);
    mutex_unlock(&transfer_lock);
    return result;
}
