/* linux/pci.h — PCI devices and drivers over the OcarinaOs PCI enumeration (hal/bus/pci). */
#pragma once
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>
#include <linux/mod_devicetable.h>
#include <linux/pci_regs.h>
#include <linux/pci_ids.h>

#define PCI_DEVFN(slot, function) ((((slot) & 0x1f) << 3) | ((function) & 0x07))
#define PCI_SLOT(devfn)           (((devfn) >> 3) & 0x1f)
#define PCI_FUNC(devfn)           ((devfn) & 0x07)
#define PCI_ROM_RESOURCE          6
#define DEVICE_COUNT_RESOURCE     7
#define PCI_POSSIBLE_ERROR(value) ((value) == ((typeof(value))~0))
#define PCIBIOS_SUCCESSFUL          0x00
#define PCIBIOS_BAD_REGISTER_NUMBER 0x87

#define PCI_DEVICE(vendor_id, device_id) .vendor = (vendor_id), .device = (device_id), \
    .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID
#define PCI_DEVICE_SUB(vendor_id, device_id, subvendor_id, subdevice_id) .vendor = (vendor_id), \
    .device = (device_id), .subvendor = (subvendor_id), .subdevice = (subdevice_id)
#define PCI_DEVICE_CLASS(class_value, class_mask_value) .class = (class_value), .class_mask = (class_mask_value), \
    .vendor = PCI_ANY_ID, .device = PCI_ANY_ID, .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID
#define PCI_VDEVICE(vendor_name, device_id) .vendor = PCI_VENDOR_ID_##vendor_name, .device = (device_id), \
    .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID, 0, 0

#define PCI_IRQ_INTX      (1 << 0)
#define PCI_IRQ_LEGACY    PCI_IRQ_INTX
#define PCI_IRQ_MSI       (1 << 1)
#define PCI_IRQ_MSIX      (1 << 2)
#define PCI_IRQ_AFFINITY  (1 << 3)
#define PCI_IRQ_ALL_TYPES (PCI_IRQ_INTX | PCI_IRQ_MSI | PCI_IRQ_MSIX)

struct pci_bus {
    unsigned char number;
    int domain_nr;
};

struct pci_dev {
    struct device dev;
    struct pci_bus *bus;
    unsigned int devfn;
    unsigned short vendor;
    unsigned short device;
    unsigned short subsystem_vendor;
    unsigned short subsystem_device;
    unsigned int class;
    u8 revision;
    u8 hdr_type;
    u8 pin;
    u8 pm_cap;
    u8 msi_cap;
    u8 msix_cap;
    unsigned int irq;
    struct resource resource[DEVICE_COUNT_RESOURCE];
    u64 dma_mask;
    struct pci_driver *driver;
    unsigned int enable_count;
    unsigned int claimed_bars;
    unsigned int irq_vector_count;
    unsigned int is_busmaster:1;
    unsigned int msi_enabled:1;
    unsigned int msix_enabled:1;
    unsigned int is_virtfn:1;
    int ocarina_index;
    struct pci_bus bus_storage;
};

struct pci_driver {
    const char *name;
    const struct pci_device_id *id_table;
    int  (*probe)(struct pci_dev *dev, const struct pci_device_id *id);
    void (*remove)(struct pci_dev *dev);
    int  (*suspend)(struct pci_dev *dev, pm_message_t state);
    int  (*resume)(struct pci_dev *dev);
    void (*shutdown)(struct pci_dev *dev);
    int  (*sriov_configure)(struct pci_dev *dev, int virtual_function_count);
    const struct pci_error_handlers *err_handler;
    struct device_driver driver;
};

#define to_pci_dev(device_pointer)  container_of(device_pointer, struct pci_dev, dev)
#define to_pci_driver(driver_pointer) container_of_const(driver_pointer, struct pci_driver, driver)

#define pci_resource_start(dev, bar) ((dev)->resource[(bar)].start)
#define pci_resource_end(dev, bar)   ((dev)->resource[(bar)].end)
#define pci_resource_flags(dev, bar) ((dev)->resource[(bar)].flags)
#define pci_resource_len(dev, bar) \
    ((pci_resource_end(dev, bar) == 0) ? 0 : (pci_resource_end(dev, bar) - pci_resource_start(dev, bar) + 1))

static inline const char *pci_name(const struct pci_dev *pdev) { return dev_name(&pdev->dev); }
static inline void *pci_get_drvdata(struct pci_dev *pdev) { return dev_get_drvdata(&pdev->dev); }
static inline void pci_set_drvdata(struct pci_dev *pdev, void *data) { dev_set_drvdata(&pdev->dev, data); }
static inline bool pci_is_enabled(struct pci_dev *pdev) { return pdev->enable_count > 0; }
static inline struct pci_dev *pci_physfn(struct pci_dev *pdev) { return pdev; }

int  __pci_register_driver(struct pci_driver *driver, struct module *owner, const char *module_name);
void pci_unregister_driver(struct pci_driver *driver);
#define pci_register_driver(driver) __pci_register_driver(driver, THIS_MODULE, KBUILD_MODNAME)
#define module_pci_driver(driver_variable) module_driver(driver_variable, pci_register_driver, pci_unregister_driver)

int pci_read_config_byte(const struct pci_dev *pdev, int where, u8 *value);
int pci_read_config_word(const struct pci_dev *pdev, int where, u16 *value);
int pci_read_config_dword(const struct pci_dev *pdev, int where, u32 *value);
int pci_write_config_byte(const struct pci_dev *pdev, int where, u8 value);
int pci_write_config_word(const struct pci_dev *pdev, int where, u16 value);
int pci_write_config_dword(const struct pci_dev *pdev, int where, u32 value);

int  pci_enable_device(struct pci_dev *pdev);
int  pci_enable_device_mem(struct pci_dev *pdev);
int  pcim_enable_device(struct pci_dev *pdev);
void pci_disable_device(struct pci_dev *pdev);
void pci_set_master(struct pci_dev *pdev);
void pci_clear_master(struct pci_dev *pdev);
bool pci_device_is_present(struct pci_dev *pdev);

u8  linux_compatibility_pci_find_capability(struct pci_dev *pdev, int capability);
u8  pci_find_next_capability(struct pci_dev *pdev, u8 position, int capability);
u16 pci_find_ext_capability(struct pci_dev *pdev, int capability);

/* The OcarinaOs PCI driver already exports a pci_find_capability symbol, so the Linux one is an inline. */
static inline u8 pci_find_capability(struct pci_dev *pdev, int capability)
{
    return linux_compatibility_pci_find_capability(pdev, capability);
}

int  pci_select_bars(struct pci_dev *pdev, unsigned long flags);
int  pci_request_selected_regions(struct pci_dev *pdev, int bars, const char *name);
void pci_release_selected_regions(struct pci_dev *pdev, int bars);
int  pci_request_regions(struct pci_dev *pdev, const char *name);
void pci_release_regions(struct pci_dev *pdev);
#define pci_request_region(pdev, bar, name) pci_request_selected_regions(pdev, 1 << (bar), name)
#define pci_release_region(pdev, bar)       pci_release_selected_regions(pdev, 1 << (bar))

void __iomem *pci_iomap_range(struct pci_dev *pdev, int bar, unsigned long offset, unsigned long maximum_length);
void pci_iounmap(struct pci_dev *pdev, void __iomem *address);
#define pci_iomap(pdev, bar, maximum_length) pci_iomap_range(pdev, bar, 0, maximum_length)
#define pci_ioremap_bar(pdev, bar) ioremap(pci_resource_start(pdev, bar), pci_resource_len(pdev, bar))

int  pci_alloc_irq_vectors_affinity(struct pci_dev *pdev, unsigned int minimum, unsigned int maximum,
                                    unsigned int flags, struct irq_affinity *affinity);
void pci_free_irq_vectors(struct pci_dev *pdev);
int  pci_irq_vector(struct pci_dev *pdev, unsigned int vector);
#define pci_alloc_irq_vectors(pdev, minimum, maximum, flags) \
    pci_alloc_irq_vectors_affinity(pdev, minimum, maximum, flags, NULL)

static inline const struct cpumask *pci_irq_get_affinity(struct pci_dev *pdev, int vector)
{
    (void)pdev;
    (void)vector;
    return NULL;
}

/* SR-IOV is not supported: the same answers Linux gives with CONFIG_PCI_IOV off. */
static inline int pci_enable_sriov(struct pci_dev *pdev, int virtual_function_count)
{
    (void)pdev;
    (void)virtual_function_count;
    return -ENODEV;
}

static inline void pci_disable_sriov(struct pci_dev *pdev) { (void)pdev; }
static inline int pci_vfs_assigned(struct pci_dev *pdev) { (void)pdev; return 0; }
static inline int pci_num_vf(struct pci_dev *pdev) { (void)pdev; return 0; }

static inline void *pci_iov_get_pf_drvdata(struct pci_dev *pdev, struct pci_driver *physical_function_driver)
{
    (void)pdev;
    (void)physical_function_driver;
    return ERR_PTR(-EOPNOTSUPP);
}
