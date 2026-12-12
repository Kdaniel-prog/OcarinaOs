/* kernel/linux_compatibility/pci.c — Linux PCI bus over hal/bus/pci: delegated devices, driver matching, config space, BARs, IRQ vectors. */
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include "kernel_bridge.h"
#include "internal.h"

#define PCI_ALL_STANDARD_BARS ((1 << PCI_STD_NUM_BARS) - 1)
#define PCI_BAR_PREFETCHABLE  0x08

/* PCI devices OcarinaOs hands to Linux drivers; everything else stays with native drivers (see docs/drivers/linux-driver-compatibility.md). */
static const struct pci_device_id delegated_devices[] = {
    { PCI_DEVICE(PCI_VENDOR_ID_REDHAT_QUMRANET, 0x1005) },  /* virtio-rng, transitional */
    { PCI_DEVICE(PCI_VENDOR_ID_REDHAT_QUMRANET, 0x1044) },  /* virtio-rng, modern */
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

static const struct pci_device_id *pci_match_id(const struct pci_device_id *ids, const struct pci_dev *pdev)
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

static const struct bus_type pci_bus_type = {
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
    *value = linux_compatibility_pci_read8(pdev->ocarina_index, (u8)where);
    return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_word(const struct pci_dev *pdev, int where, u16 *value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 2 || (where & 1)) {
        *value = 0xffff;
        return PCIBIOS_BAD_REGISTER_NUMBER;
    }
    *value = linux_compatibility_pci_read16(pdev->ocarina_index, (u8)where);
    return PCIBIOS_SUCCESSFUL;
}

int pci_read_config_dword(const struct pci_dev *pdev, int where, u32 *value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 4 || (where & 3)) {
        *value = 0xffffffff;
        return PCIBIOS_BAD_REGISTER_NUMBER;
    }
    *value = linux_compatibility_pci_read32(pdev->ocarina_index, (u8)where);
    return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_word(const struct pci_dev *pdev, int where, u16 value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 2 || (where & 1))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    linux_compatibility_pci_write16(pdev->ocarina_index, (u8)where, value);
    return PCIBIOS_SUCCESSFUL;
}

int pci_write_config_dword(const struct pci_dev *pdev, int where, u32 value)
{
    if (where < 0 || where > PCI_CFG_SPACE_SIZE - 4 || (where & 3))
        return PCIBIOS_BAD_REGISTER_NUMBER;
    linux_compatibility_pci_write32(pdev->ocarina_index, (u8)where, value);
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

static int pci_enable_resources(struct pci_dev *pdev, unsigned long resource_types)
{
    u16 command_bits = 0;
    for (int bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        unsigned long flags = pci_resource_flags(pdev, bar) & resource_types;
        if (flags & IORESOURCE_IO)
            command_bits |= PCI_COMMAND_IO;
        if (flags & IORESOURCE_MEM)
            command_bits |= PCI_COMMAND_MEMORY;
    }
    if (pdev->enable_count++ == 0)
        pci_command_update(pdev, command_bits, 0);
    return 0;
}

int pci_enable_device(struct pci_dev *pdev)
{
    return pci_enable_resources(pdev, IORESOURCE_IO | IORESOURCE_MEM);
}

int pci_enable_device_mem(struct pci_dev *pdev)
{
    return pci_enable_resources(pdev, IORESOURCE_MEM);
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
    if (pdev->enable_count && --pdev->enable_count == 0)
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
    for (int remaining = PCI_FIND_CAP_TTL; remaining > 0 && position >= 0x40; remaining--) {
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

u8 linux_compatibility_pci_find_capability(struct pci_dev *pdev, int capability)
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
    if (pdev->claimed_bars & bars)
        return -EBUSY;
    pdev->claimed_bars |= bars;
    return 0;
}

void pci_release_selected_regions(struct pci_dev *pdev, int bars)
{
    pdev->claimed_bars &= ~bars;
}

int pci_request_regions(struct pci_dev *pdev, const char *name)
{
    return pci_request_selected_regions(pdev, pci_select_bars(pdev, IORESOURCE_IO | IORESOURCE_MEM), name);
}

void pci_release_regions(struct pci_dev *pdev)
{
    pci_release_selected_regions(pdev, PCI_ALL_STANDARD_BARS);
}

void __iomem *pci_iomap_range(struct pci_dev *pdev, int bar, unsigned long offset, unsigned long maximum_length)
{
    resource_size_t start = pci_resource_start(pdev, bar);
    resource_size_t length = pci_resource_len(pdev, bar);
    if (!length || offset >= length)
        return NULL;
    start += offset;
    length -= offset;
    if (maximum_length && maximum_length < length)
        length = maximum_length;
    if (pci_resource_flags(pdev, bar) & IORESOURCE_IO)
        return ioport_map(start, length);
    return ioremap(start, length);
}

void pci_iounmap(struct pci_dev *pdev, void __iomem *address)
{
    (void)pdev;
    if (!__linux_compatibility_is_port(address))
        iounmap(address);
}

/* Only INTx exists until H1 brings MSI/MSI-X; drivers fall back to INTx exactly as on a machine without MSI. */
int pci_alloc_irq_vectors_affinity(struct pci_dev *pdev, unsigned int minimum, unsigned int maximum,
                                   unsigned int flags, struct irq_affinity *affinity)
{
    (void)maximum;
    (void)affinity;
    if (!(flags & PCI_IRQ_INTX) || !pdev->irq || minimum > 1)
        return -ENOSPC;
    pdev->irq_vector_count = 1;
    return 1;
}

void pci_free_irq_vectors(struct pci_dev *pdev)
{
    pdev->irq_vector_count = 0;
}

int pci_irq_vector(struct pci_dev *pdev, unsigned int vector)
{
    return vector == 0 && pdev->irq_vector_count ? (int)pdev->irq : -EINVAL;
}

static void pci_resources_read(struct pci_dev *pdev)
{
    for (int bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
        linux_compatibility_pci_bar_t decoded;
        if (!linux_compatibility_pci_bar(pdev->ocarina_index, bar, &decoded) || !decoded.size)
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
    kfree(to_pci_dev(dev));
}

static void pci_device_create(int index)
{
    struct pci_dev *pdev = kzalloc(sizeof(*pdev), GFP_KERNEL);
    linux_compatibility_pci_location_t location;
    u32 class_revision;
    u8 interrupt_line;
    if (!pdev)
        return;
    pdev->ocarina_index = index;
    linux_compatibility_pci_location(index, &location);
    pdev->bus_storage.number = location.bus;
    pdev->bus = &pdev->bus_storage;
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
    pci_read_config_byte(pdev, PCI_INTERRUPT_LINE, &interrupt_line);
    pdev->irq = pdev->pin && interrupt_line && interrupt_line != 0xff ? interrupt_line : 0;
    pdev->pm_cap = pci_find_capability(pdev, PCI_CAP_ID_PM);
    pdev->msi_cap = pci_find_capability(pdev, PCI_CAP_ID_MSI);
    pdev->msix_cap = pci_find_capability(pdev, PCI_CAP_ID_MSIX);
    pdev->dma_mask = DMA_BIT_MASK(32);
    pdev->dev.dma_mask = &pdev->dma_mask;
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
}

int linux_compatibility_pci_discover(void)
{
    int delegated = 0;
    if (bus_register(&pci_bus_type))
        return 0;
    for (int index = 0; index < linux_compatibility_pci_device_count(); index++) {
        struct pci_dev probe_identity = { .ocarina_index = index, .subsystem_vendor = 0, .subsystem_device = 0 };
        pci_read_config_word(&probe_identity, PCI_VENDOR_ID, &probe_identity.vendor);
        pci_read_config_word(&probe_identity, PCI_DEVICE_ID, &probe_identity.device);
        if (!pci_match_id(delegated_devices, &probe_identity))
            continue;
        pci_device_create(index);
        delegated++;
    }
    return delegated;
}
