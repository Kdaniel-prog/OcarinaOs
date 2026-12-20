/* kernel/driver_compatibility/linux/device/pci.c — Linux PCI bus over kernel/hal/bus/pci: delegated devices, driver matching, config space, BARs. */
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define PCI_ALL_STANDARD_BARS ((1 << PCI_STD_NUM_BARS) - 1)
#define PCI_BAR_PREFETCHABLE  0x08
#define PCI_CAPABILITY_LIST_LIMIT 48   /* drivers/pci/pci.h PCI_FIND_CAP_TTL: guards against looped lists */
#define PCI_FLR_DELAY_MILLISECONDS   100  /* PCIe 6.0 sec 6.6.2: wait this long after an FLR before the first access */
#define PCI_FLR_ATTEMPTS             10
#define PCI_HEADER_DWORDS            16
#define PCI_D3HOT_DELAY_MILLISECONDS 10   /* PCI PM 1.2 recovery time around D3hot (drivers/pci/pci.h PCI_PM_D3HOT_WAIT) */

/* What the shim keeps next to each delegated struct pci_dev. */
struct shim_pci_device {
    struct pci_dev pci;
    struct pci_bus bus;
    int            ocarina_index;
    int            claimed_bars;
    void __iomem  *iomap_table[PCI_STD_NUM_BARS];   /* pcim_iomap_table */
};

/* The live delegated devices by OcarinaOs PCI index; a slot is empty until the device is created and after it is removed. */
static struct shim_pci_device **registered_devices;
static int registered_device_count;
static DEFINE_MUTEX(rescan_remove_mutex);

int linux_compatibility_pci_device_index(const struct pci_dev *pdev)
{
    return container_of(pdev, struct shim_pci_device, pci)->ocarina_index;
}

/* PCI devices OcarinaOs hands to Linux drivers; everything else stays with native drivers (see docs/drivers/linux-driver-compatibility.md). */
static const struct pci_device_id delegated_devices[] = {
    { PCI_DEVICE(PCI_VENDOR_ID_REDHAT_QUMRANET, 0x1005) },  /* virtio-rng, transitional */
    { PCI_DEVICE(PCI_VENDOR_ID_REDHAT_QUMRANET, 0x1044) },  /* virtio-rng, modern */
    { PCI_DEVICE(PCI_VENDOR_ID_REALTEK, 0xc822) },          /* rtw88: RTL8822CE */
    { PCI_DEVICE(PCI_VENDOR_ID_REALTEK, 0xc82f) },          /* rtw88: RTL8822CE */
    { PCI_DEVICE(PCI_VENDOR_ID_REALTEK, 0x8852) },          /* rtw89: RTL8852AE */
    { PCI_DEVICE(PCI_VENDOR_ID_REALTEK, 0xa85a) },          /* rtw89: RTL8852AE */
    { PCI_DEVICE(PCI_VENDOR_ID_MEDIATEK, 0x7961) },         /* mt76: MT7921E */
    { PCI_DEVICE(PCI_VENDOR_ID_MEDIATEK, 0x7922) },         /* mt76: MT7922 */
    { PCI_DEVICE(PCI_VENDOR_ID_MEDIATEK, 0x0608) },         /* mt76: MT7921E variant */
    { PCI_DEVICE(PCI_VENDOR_ID_MEDIATEK, 0x0616) },         /* mt76: MT7922 variant */
    { PCI_DEVICE(PCI_VENDOR_ID_MEDIATEK, 0x7920) },         /* mt76: MT7920 */
    /* iwlwifi: every Intel wireless network controller (class 0x0280); its own ID table picks the chips it supports. */
    { .vendor = PCI_VENDOR_ID_INTEL, .device = PCI_ANY_ID, .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID,
      .class = PCI_CLASS_NETWORK_OTHER << 8, .class_mask = 0xffff00 },
    { 0 }
};

/* GPUs Linux's DRM drivers take over with ocarina.drm=linux; kernel/drm keeps them otherwise. */
static const struct pci_device_id delegated_graphics_devices[] = {
    { PCI_DEVICE(PCI_VENDOR_ID_REDHAT_QUMRANET, 0x1050) },  /* virtio-gpu and virtio-vga */
    { PCI_DEVICE(0x1234, 0x1111) },                          /* QEMU standard VGA and bochs-display (bochs driver) */
    { PCI_DEVICE(PCI_VENDOR_ID_CIRRUS, PCI_DEVICE_ID_CIRRUS_5446) },  /* QEMU cirrus-vga (cirrus-qemu driver) */
    { 0 }
};

static bool pci_id_matches(const struct pci_device_id *id, const struct pci_dev *pdev)
{
    return (id->vendor == (u32)PCI_ANY_ID || id->vendor == pdev->vendor) &&
           (id->device == (u32)PCI_ANY_ID || id->device == pdev->device) &&
           (id->subvendor == (u32)PCI_ANY_ID || id->subvendor == pdev->subsystem_vendor) &&
           (id->subdevice == (u32)PCI_ANY_ID || id->subdevice == pdev->subsystem_device) &&
           !((id->class ^ pdev->class) & id->class_mask);
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids, struct pci_dev *pdev)
{
    for (; ids && (ids->vendor || ids->subvendor || ids->class_mask); ids++)
        if (pci_id_matches(ids, pdev))
            return ids;
    return NULL;
}

static int pci_bus_match(struct device *dev, const struct device_driver *driver)
{
    return pci_match_id(to_pci_driver(driver)->id_table, to_pci_dev(dev)) != NULL;
}

static int pci_device_probe(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    struct pci_driver *driver = to_pci_driver(dev->driver);
    pdev->driver = driver;
    int error = driver->probe(pdev, pci_match_id(driver->id_table, pdev));
    if (error)
        pdev->driver = NULL;
    return error;
}

static void pci_device_remove(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    if (pdev->driver && pdev->driver->remove)
        pdev->driver->remove(pdev);
    pdev->driver = NULL;
}

const struct bus_type pci_bus_type = {
    .name   = "pci",
    .match  = pci_bus_match,
    .probe  = pci_device_probe,
    .remove = pci_device_remove,
};

int __pci_register_driver(struct pci_driver *driver, struct module *owner, const char *module_name)
{
    driver->driver.name = driver->name;
    driver->driver.bus = &pci_bus_type;
    driver->driver.owner = owner;
    driver->driver.mod_name = module_name;
    pr_info("pci: driver %s registered\n", driver->name);
    return driver_register(&driver->driver);
}

void pci_unregister_driver(struct pci_driver *driver)
{
    driver_unregister(&driver->driver);
}

int pci_read_config_byte(const struct pci_dev *pdev, int where, u8 *value)
{
    if (where < 0 || where >= PCI_CFG_SPACE_SIZE) {
        *value = 0xff;
        return PCIBIOS_BAD_REGISTER_NUMBER;
    }
    *value = linux_compatibility_pci_read8(linux_compatibility_pci_device_index(pdev), (u8)where);
    return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_word(const struct pci_dev *pdev, int where, u16 *value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 2 || (where & 1)) {
        *value = 0xffff;
        return PCIBIOS_BAD_REGISTER_NUMBER;
    }
    *value = linux_compatibility_pci_read16(linux_compatibility_pci_device_index(pdev), (u8)where);
    return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_dword(const struct pci_dev *pdev, int where, u32 *value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 4 || (where & 3)) {
        *value = 0xffffffff;
        return PCIBIOS_BAD_REGISTER_NUMBER;
    }
    *value = linux_compatibility_pci_read32(linux_compatibility_pci_device_index(pdev), (u8)where);
    return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_word(const struct pci_dev *pdev, int where, u16 value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 2 || (where & 1))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    linux_compatibility_pci_write16(linux_compatibility_pci_device_index(pdev), (u8)where, value);
    return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_dword(const struct pci_dev *pdev, int where, u32 value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 4 || (where & 3))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    linux_compatibility_pci_write32(linux_compatibility_pci_device_index(pdev), (u8)where, value);
    return PCIBIOS_SUCCESSFUL;
}

/* The shared PCI driver has no byte write, so bytes go through their aligned 16-bit word. */
int pci_write_config_byte(const struct pci_dev *pdev, int where, u8 value)
{
    u16 word;
    int error = pci_read_config_word(pdev, where & ~1, &word);
    if (error)
        return error;
    unsigned int shift = (where & 1) * 8;
    word = (u16)((word & ~(0xff << shift)) | (value << shift));
    return pci_write_config_word(pdev, where & ~1, word);
}

static void pci_command_update(struct pci_dev *pdev, u16 set_bits, u16 clear_bits)
{
    u16 command;
    pci_read_config_word(pdev, PCI_COMMAND, &command);
    pci_write_config_word(pdev, PCI_COMMAND, (u16)((command | set_bits) & ~clear_bits));
}

static int pci_command_enable_for_resources(struct pci_dev *pdev, unsigned long resource_types)
{
    u16 command_bits = 0;
    for (int bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        unsigned long flags = pci_resource_flags(pdev, bar) & resource_types;
        if (flags & IORESOURCE_IO)
            command_bits |= PCI_COMMAND_IO;
        if (flags & IORESOURCE_MEM)
            command_bits |= PCI_COMMAND_MEMORY;
    }
    if (atomic_inc_return(&pdev->enable_cnt) == 1)
        pci_command_update(pdev, command_bits, 0);
    return 0;
}

int pci_enable_device(struct pci_dev *pdev)
{
    return pci_command_enable_for_resources(pdev, IORESOURCE_IO | IORESOURCE_MEM);
}

int pci_enable_device_mem(struct pci_dev *pdev)
{
    return pci_command_enable_for_resources(pdev, IORESOURCE_MEM);
}

static void pci_disable_device_action(void *data)
{
    pci_disable_device(data);
}

int pcim_enable_device(struct pci_dev *pdev)
{
    int error = pci_enable_device(pdev);
    return error ? error : devm_add_action_or_reset(&pdev->dev, pci_disable_device_action, pdev);
}

void pci_disable_device(struct pci_dev *pdev)
{
    if (atomic_read(&pdev->enable_cnt) && atomic_dec_return(&pdev->enable_cnt) == 0)
        pci_clear_master(pdev);
}

void pci_set_master(struct pci_dev *pdev)
{
    pci_command_update(pdev, PCI_COMMAND_MASTER, 0);
    pdev->is_busmaster = 1;
}

void pci_clear_master(struct pci_dev *pdev)
{
    pci_command_update(pdev, 0, PCI_COMMAND_MASTER);
    pdev->is_busmaster = 0;
}

bool pci_device_is_present(struct pci_dev *pdev)
{
    u16 vendor;
    pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor);
    return !PCI_POSSIBLE_ERROR(vendor);
}

static u8 pci_capability_walk(struct pci_dev *pdev, u8 position, int capability)
{
    for (int remaining = PCI_CAPABILITY_LIST_LIMIT; remaining > 0 && position >= 0x40; remaining--) {
        u8 identifier;
        position &= ~3;
        pci_read_config_byte(pdev, position + PCI_CAP_LIST_ID, &identifier);
        if (identifier == 0xff)
            break;
        if (identifier == capability)
            return position;
        pci_read_config_byte(pdev, position + PCI_CAP_LIST_NEXT, &position);
    }
    return 0;
}

u8 pci_find_capability(struct pci_dev *pdev, int capability)
{
    u16 status;
    u8 position;
    pci_read_config_word(pdev, PCI_STATUS, &status);
    if (!(status & PCI_STATUS_CAP_LIST))
        return 0;
    pci_read_config_byte(pdev, PCI_CAPABILITY_LIST, &position);
    return pci_capability_walk(pdev, position, capability);
}

u8 pci_find_next_capability(struct pci_dev *pdev, u8 position, int capability)
{
    u8 next;
    pci_read_config_byte(pdev, position + PCI_CAP_LIST_NEXT, &next);
    return pci_capability_walk(pdev, next, capability);
}

/* Extended configuration space needs PCIe ECAM, which arrives with phase H1. */
u16 pci_find_ext_capability(struct pci_dev *pdev, int capability)
{
    (void)pdev;
    (void)capability;
    return 0;
}

int pci_select_bars(struct pci_dev *pdev, unsigned long flags)
{
    int bars = 0;
    for (int bar = 0; bar < PCI_STD_NUM_BARS; bar++)
        if (pci_resource_flags(pdev, bar) & flags)
            bars |= 1 << bar;
    return bars;
}

int pci_request_selected_regions(struct pci_dev *pdev, int bars, const char *name)
{
    (void)name;
    struct shim_pci_device *shim = container_of(pdev, struct shim_pci_device, pci);
    if (shim->claimed_bars & bars)
        return -EBUSY;
    shim->claimed_bars |= bars;
    return 0;
}

void pci_release_selected_regions(struct pci_dev *pdev, int bars)
{
    container_of(pdev, struct shim_pci_device, pci)->claimed_bars &= ~bars;
}

int pci_request_regions(struct pci_dev *pdev, const char *name)
{
    return pci_request_selected_regions(pdev, pci_select_bars(pdev, IORESOURCE_IO | IORESOURCE_MEM), name);
}

void pci_release_regions(struct pci_dev *pdev)
{
    pci_release_selected_regions(pdev, PCI_ALL_STANDARD_BARS);
}

static void pci_resources_read(struct pci_dev *pdev)
{
    for (int bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        linux_compatibility_pci_bar_t decoded;
        if (!linux_compatibility_pci_bar(linux_compatibility_pci_device_index(pdev), bar, &decoded) || !decoded.size)
            continue;
        struct resource *resource = &pdev->resource[bar];
        resource->start = decoded.address;
        resource->end = decoded.address + decoded.size - 1;
        resource->name = pci_name(pdev);
        if (decoded.is_io_space) {
            resource->flags = IORESOURCE_IO;
            continue;
        }
        u32 low;
        pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0 + bar * 4, &low);
        resource->flags = IORESOURCE_MEM | (low & PCI_BAR_PREFETCHABLE ? IORESOURCE_PREFETCH : 0);
        if (decoded.is_64_bit) {
            resource->flags |= IORESOURCE_MEM_64;
            bar++;
        }
    }
}

static void pci_release_device(struct device *dev)
{
    kfree(container_of(to_pci_dev(dev), struct shim_pci_device, pci));
}

static void pci_device_create(int index)
{
    struct shim_pci_device *shim = kzalloc(sizeof(*shim), GFP_KERNEL);
    linux_compatibility_pci_location_t location;
    u32 class_revision;
    if (!shim)
        return;
    struct pci_dev *pdev = &shim->pci;
    shim->ocarina_index = index;
    linux_compatibility_pci_location(index, &location);
    shim->bus.number = location.bus;
    pdev->bus = &shim->bus;
    pdev->devfn = PCI_DEVFN(location.device, location.function);
    pci_read_config_word(pdev, PCI_VENDOR_ID, &pdev->vendor);
    pci_read_config_word(pdev, PCI_DEVICE_ID, &pdev->device);
    pci_read_config_dword(pdev, PCI_REVISION_ID, &class_revision);
    pdev->class = class_revision >> 8;
    pdev->revision = (u8)class_revision;
    pci_read_config_byte(pdev, PCI_HEADER_TYPE, &pdev->hdr_type);
    pci_read_config_word(pdev, PCI_SUBSYSTEM_VENDOR_ID, &pdev->subsystem_vendor);
    pci_read_config_word(pdev, PCI_SUBSYSTEM_ID, &pdev->subsystem_device);
    pci_read_config_byte(pdev, PCI_INTERRUPT_PIN, &pdev->pin);
    pdev->irq = linux_compatibility_pci_intx_irq(index);
    pdev->pm_cap = pci_find_capability(pdev, PCI_CAP_ID_PM);
    pdev->msi_cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);
    pdev->msix_cap = pci_find_capability(pdev, PCI_CAP_ID_MSIX);
    pdev->pcie_cap = pci_find_capability(pdev, PCI_CAP_ID_EXP);
    if (pdev->pcie_cap)
        pci_read_config_word(pdev, pdev->pcie_cap + PCI_EXP_FLAGS, &pdev->pcie_flags_reg);
    spin_lock_init(&pdev->pcie_cap_lock);
    pdev->dma_mask = DMA_BIT_MASK(32);
    pdev->dev.dma_mask = &pdev->dma_mask;
    pdev->dev.dma_parms = &pdev->dma_parms;
    pdev->dev.coherent_dma_mask = DMA_BIT_MASK(32);
    pdev->dev.bus = &pci_bus_type;
    pdev->dev.release = pci_release_device;
    device_initialize(&pdev->dev);
    if (dev_set_name(&pdev->dev, "0000:%02x:%02x.%u", location.bus, location.device, location.function)) {
        put_device(&pdev->dev);
        return;
    }
    pci_resources_read(pdev);
    printk(KERN_INFO "pci %s: [%04x:%04x] delegated to Linux drivers\n", pci_name(pdev), pdev->vendor, pdev->device);
    if (device_add(&pdev->dev))
        put_device(&pdev->dev);
    else
        registered_devices[index] = shim;
}

/* Creates every delegated device that is not registered yet; returns how many. */
static int pci_devices_create_missing(void)
{
    int created = 0;
    for (int index = 0; index < registered_device_count; index++) {
        struct shim_pci_device probe_identity = { .ocarina_index = index };
        u32 class_revision;
        if (registered_devices[index])
            continue;
        pci_read_config_word(&probe_identity.pci, PCI_VENDOR_ID, &probe_identity.pci.vendor);
        pci_read_config_word(&probe_identity.pci, PCI_DEVICE_ID, &probe_identity.pci.device);
        pci_read_config_dword(&probe_identity.pci, PCI_REVISION_ID, &class_revision);
        probe_identity.pci.class = class_revision >> 8;
        if (!pci_match_id(delegated_devices, &probe_identity.pci) &&
            !(linux_compatibility_graphics_enabled() && pci_match_id(delegated_graphics_devices, &probe_identity.pci)))
            continue;
        pci_device_create(index);
        created += registered_devices[index] != NULL;
    }
    return created;
}

int linux_compatibility_pci_discover(void)
{
    if (bus_register(&pci_bus_type))
        return 0;
    registered_device_count = linux_compatibility_pci_device_count();
    registered_devices = kcalloc(registered_device_count, sizeof(*registered_devices), GFP_KERNEL);
    return registered_devices ? pci_devices_create_missing() : 0;
}

/* Capability version 2 implements every register; version 1 ends after the link registers (endpoints have no others). */
static bool pcie_register_implemented(struct pci_dev *pdev, int position)
{
    return pci_is_pcie(pdev) && ((pcie_caps_reg(pdev) & PCI_EXP_FLAGS_VERS) > 1 || position < PCI_EXP_SLTCAP);
}

int pcie_capability_read_word(struct pci_dev *pdev, int position, u16 *value)
{
    *value = 0;
    if (position & 1)
        return PCIBIOS_BAD_REGISTER_NUMBER;
    if (!pcie_register_implemented(pdev, position))
        return 0;   // unimplemented registers read as zero, as drivers/pci/access.c reports them
    return pci_read_config_word(pdev, pci_pcie_cap(pdev) + position, value);
}

int pcie_capability_clear_and_set_word_unlocked(struct pci_dev *pdev, int position, u16 clear, u16 set)
{
    u16 value;
    int error = pcie_capability_read_word(pdev, position, &value);
    if (error || !pcie_register_implemented(pdev, position))
        return error;
    return pci_write_config_word(pdev, pci_pcie_cap(pdev) + position, (value & ~clear) | set);
}

int pcie_capability_clear_and_set_word_locked(struct pci_dev *pdev, int position, u16 clear, u16 set)
{
    unsigned long flags;
    spin_lock_irqsave(&pdev->pcie_cap_lock, flags);
    int error = pcie_capability_clear_and_set_word_unlocked(pdev, position, clear, set);
    spin_unlock_irqrestore(&pdev->pcie_cap_lock, flags);
    return error;
}

/* D0 to D3hot through the PM capability; D3cold needs ACPI power resources and is treated as D3hot. */
int pci_set_power_state(struct pci_dev *pdev, pci_power_t state)
{
    u16 control;
    if (state > PCI_D3hot)
        state = PCI_D3hot;
    if (!pdev->pm_cap)
        return state == PCI_D0 ? 0 : -EIO;
    if (pdev->current_state == state)
        return 0;
    pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &control);
    control = (control & ~PCI_PM_CTRL_STATE_MASK) | (__force u16)state;
    pci_write_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, control);
    if (state == PCI_D3hot || pdev->current_state == PCI_D3hot)
        msleep(PCI_D3HOT_DELAY_MILLISECONDS);
    pdev->current_state = state;
    return 0;
}

bool pci_pme_capable(struct pci_dev *pdev, pci_power_t state)
{
    u16 capabilities;
    if (!pdev->pm_cap)
        return false;
    pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_PMC, &capabilities);
    return FIELD_GET(PCI_PM_CAP_PME_MASK, capabilities) & BIT((__force int)state);
}

int pci_enable_wake(struct pci_dev *pdev, pci_power_t state, bool enable)
{
    u16 control;
    if (!pdev->pm_cap)
        return enable ? -EINVAL : 0;
    if (enable && !pci_pme_capable(pdev, state))
        return -EINVAL;
    pci_read_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, &control);
    control = enable ? control | PCI_PM_CTRL_PME_ENABLE : control & ~PCI_PM_CTRL_PME_ENABLE;
    pci_write_config_word(pdev, pdev->pm_cap + PCI_PM_CTRL, control | PCI_PM_CTRL_PME_STATUS);   // the status bit is write-1-to-clear
    return 0;
}

static struct shim_pci_device *shim_of(struct pci_dev *pdev)
{
    return container_of(pdev, struct shim_pci_device, pci);
}

struct pci_dev *pci_dev_get(struct pci_dev *pdev)
{
    if (pdev)
        get_device(&pdev->dev);
    return pdev;
}

void pci_dev_put(struct pci_dev *pdev)
{
    if (pdev)
        put_device(&pdev->dev);
}

/* The next registered device after 'from' (or the first) that passes the test; drops the reference on 'from'. */
static struct pci_dev *pci_device_find_after(struct pci_dev *from, bool (*matches)(const struct pci_dev *pdev, const void *key),
                                             const void *key)
{
    for (int index = from ? shim_of(from)->ocarina_index + 1 : 0; index < registered_device_count; index++) {
        struct shim_pci_device *shim = registered_devices[index];
        if (!shim || !matches(&shim->pci, key))
            continue;
        pci_dev_put(from);
        return pci_dev_get(&shim->pci);
    }
    pci_dev_put(from);
    return NULL;
}

struct pci_id_key {
    unsigned int vendor;
    unsigned int device;
};

static bool pci_id_key_matches(const struct pci_dev *pdev, const void *key)
{
    const struct pci_id_key *id = key;
    return (id->vendor == (u32)PCI_ANY_ID || id->vendor == pdev->vendor) && (id->device == (u32)PCI_ANY_ID || id->device == pdev->device);
}

/* Only devices delegated to Linux drivers are visible; the other PCI devices belong to native drivers. */
struct pci_dev *pci_get_device(unsigned int vendor, unsigned int device, struct pci_dev *from)
{
    struct pci_id_key key = { .vendor = vendor, .device = device };
    return pci_device_find_after(from, pci_id_key_matches, &key);
}

static bool pci_slot_matches(const struct pci_dev *pdev, const void *key)
{
    const struct pci_dev *slot = key;
    return pdev->bus->number == slot->bus->number && pdev->devfn == slot->devfn;
}

struct pci_dev *pci_get_slot(struct pci_bus *bus, unsigned int devfn)
{
    struct pci_dev slot = { .bus = bus, .devfn = devfn };
    return pci_device_find_after(NULL, pci_slot_matches, &slot);
}

static bool pci_bus_matches(const struct pci_dev *pdev, const void *key)
{
    return pdev->bus->number == ((const struct pci_bus *)key)->number;
}

/* vga_switcheroo's D3cold: the bridge above cut the power of every function on the GPU's bus. */
void pci_bus_set_current_state(struct pci_bus *bus, pci_power_t state)
{
    for (struct pci_dev *pdev = pci_device_find_after(NULL, pci_bus_matches, bus); pdev;
         pdev = pci_device_find_after(pdev, pci_bus_matches, bus))
        pdev->current_state = state;
}

void pci_resume_bus(struct pci_bus *bus)
{
    for (struct pci_dev *pdev = bus ? pci_device_find_after(NULL, pci_bus_matches, bus) : NULL; pdev;
         pdev = pci_device_find_after(pdev, pci_bus_matches, bus))
        pm_request_resume(&pdev->dev);
}

void pci_lock_rescan_remove(void)
{
    mutex_lock(&rescan_remove_mutex);
}

void pci_unlock_rescan_remove(void)
{
    mutex_unlock(&rescan_remove_mutex);
}

void pci_stop_and_remove_bus_device(struct pci_dev *pdev)
{
    registered_devices[shim_of(pdev)->ocarina_index] = NULL;
    device_release_driver(&pdev->dev);
    device_del(&pdev->dev);
    put_device(&pdev->dev);
}

/* There are no bridges, so the highest bus number behind a bus is its own. */
unsigned int pci_rescan_bus(struct pci_bus *bus)
{
    pci_devices_create_missing();
    return bus->number;
}

/* A BAR the device lost (runtime PM) gets its address back from the resource read at discovery. */
int pci_assign_resource(struct pci_dev *pdev, int bar)
{
    struct resource *resource = &pdev->resource[bar];
    u32 low;
    int offset = PCI_BASE_ADDRESS_0 + bar * 4;
    if (!resource->flags)
        return -EINVAL;
    pci_read_config_dword(pdev, offset, &low);
    u32 type_bits = low & (resource->flags & IORESOURCE_IO ? ~PCI_BASE_ADDRESS_IO_MASK : ~PCI_BASE_ADDRESS_MEM_MASK);
    pci_write_config_dword(pdev, offset, lower_32_bits(resource->start) | type_bits);
    if (resource->flags & IORESOURCE_MEM_64)
        pci_write_config_dword(pdev, offset + 4, upper_32_bits(resource->start));
    return 0;
}

/* Function level reset through the PCIe capability; the header registers are restored afterwards. */
int pci_reset_function(struct pci_dev *pdev)
{
    u32 saved[PCI_HEADER_DWORDS];
    u32 capabilities;
    if (!pci_is_pcie(pdev))
        return -ENOTTY;
    pci_read_config_dword(pdev, pdev->pcie_cap + PCI_EXP_DEVCAP, &capabilities);
    if (!(capabilities & PCI_EXP_DEVCAP_FLR))
        return -ENOTTY;
    for (int dword = 1; dword < PCI_HEADER_DWORDS; dword++)
        pci_read_config_dword(pdev, dword * 4, &saved[dword]);
    pcie_capability_clear_and_set_word_locked(pdev, PCI_EXP_DEVCTL, 0, PCI_EXP_DEVCTL_BCR_FLR);
    for (int attempt = 0; attempt < PCI_FLR_ATTEMPTS; attempt++) {
        msleep(PCI_FLR_DELAY_MILLISECONDS);
        if (pci_device_is_present(pdev)) {
            for (int dword = PCI_HEADER_DWORDS - 1; dword > 0; dword--)   // the command register (dword 1) goes last
                pci_write_config_dword(pdev, dword * 4, saved[dword]);
            return 0;
        }
    }
    return -ENOTTY;
}

static void pcim_regions_release(void *data)
{
    pci_release_regions(data);
}

int pcim_request_all_regions(struct pci_dev *pdev, const char *name)
{
    int error = pci_request_regions(pdev, name);
    return error ? error : devm_add_action_or_reset(&pdev->dev, pcim_regions_release, pdev);
}

static void pcim_iomap_release(void *data)
{
    void __iomem **slot = data;
    iounmap(*slot);
    *slot = NULL;
}

void __iomem *pcim_iomap(struct pci_dev *pdev, int bar, unsigned long maximum_length)
{
    void __iomem **slot = &shim_of(pdev)->iomap_table[bar];
    if (WARN_ON(*slot))
        return NULL;
    *slot = pci_iomap(pdev, bar, maximum_length);
    if (*slot && devm_add_action_or_reset(&pdev->dev, pcim_iomap_release, slot))
        return NULL;
    return *slot;
}

void __iomem *const *pcim_iomap_table(struct pci_dev *pdev)
{
    return shim_of(pdev)->iomap_table;
}

int pcim_iomap_regions(struct pci_dev *pdev, int mask, const char *name)
{
    int error = pci_request_selected_regions(pdev, mask, name);
    if (!error)
        error = devm_add_action_or_reset(&pdev->dev, pcim_regions_release, pdev);
    for (int bar = 0; !error && bar < PCI_STD_NUM_BARS; bar++)
        if ((mask & BIT(bar)) && !pcim_iomap(pdev, bar, 0))
            error = -ENOMEM;
    return error;
}
