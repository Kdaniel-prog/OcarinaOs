/* kernel/driver_compatibility/linux/device/property.c — firmware-node properties: shim devices carry no ACPI or device-tree node, so every lookup reports none (see docs/drivers/bluetooth.md). */
#include <linux/device.h>
#include <linux/property.h>

struct fwnode_handle *__dev_fwnode(struct device *dev)
{
    return dev->fwnode;
}

/* Linux's answer for a missing node (fwnode_call_int_op on NULL); hci_sync then keeps the controller's own address. */
int fwnode_property_read_u8_array(const struct fwnode_handle *fwnode, const char *name, u8 *values, size_t count)
{
    (void)fwnode, (void)name, (void)values, (void)count;
    return -EINVAL;
}
