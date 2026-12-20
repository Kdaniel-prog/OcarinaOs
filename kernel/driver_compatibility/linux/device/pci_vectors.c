/* kernel/driver_compatibility/linux/device/pci_vectors.c — Linux interrupt numbers of PCI devices: INTx, MSI and MSI-X vectors (pci_alloc_irq_vectors). */
#include <linux/pci.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/errno.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define PCI_IRQ_BASE                32     /* Linux interrupt number of delegated PCI device 0's INTx; 0 means none */
#define PCI_MESSAGE_IRQ_BASE        4096   /* message vectors are numbered above every INTx number */

unsigned int linux_compatibility_pci_intx_irq(int index)
{
    return PCI_IRQ_BASE + index;
}

static unsigned int message_irq(int index, int vector_number)
{
    return PCI_MESSAGE_IRQ_BASE + index * LINUX_COMPATIBILITY_MESSAGE_VECTORS_MAXIMUM + vector_number;
}

bool linux_compatibility_pci_interrupt_source(unsigned int irq, linux_compatibility_interrupt_source_t *source)
{
    int device_count = linux_compatibility_pci_device_count();
    if (irq >= PCI_MESSAGE_IRQ_BASE) {
        source->device_index = (int)((irq - PCI_MESSAGE_IRQ_BASE) / LINUX_COMPATIBILITY_MESSAGE_VECTORS_MAXIMUM);
        source->vector_number = (int)((irq - PCI_MESSAGE_IRQ_BASE) % LINUX_COMPATIBILITY_MESSAGE_VECTORS_MAXIMUM);
        return source->device_index < device_count &&
               source->vector_number < linux_compatibility_pci_message_vector_count(source->device_index);
    }
    source->device_index = (int)irq - PCI_IRQ_BASE;
    source->vector_number = LINUX_COMPATIBILITY_INTX;
    return irq >= PCI_IRQ_BASE && source->device_index < device_count;
}

static int message_vectors_enable(struct pci_dev *pdev, int count, bool msix)
{
    int index = linux_compatibility_pci_device_index(pdev);
    if (!linux_compatibility_pci_message_vectors_enable(index, count, msix))
        return -ENOSPC;
    pdev->msix_enabled = msix;
    pdev->msi_enabled = !msix;
    pdev->irq = message_irq(index, 0);
    pci_info(pdev, "%d %s vector%s\n", count, msix ? "MSI-X" : "MSI", count == 1 ? "" : "s");
    return count;
}

/* MSI-X first, then one MSI vector, then INTx, as drivers/pci/msi/api.c; affinity is meaningless with one CPU for Linux code. */
int pci_alloc_irq_vectors_affinity(struct pci_dev *pdev, unsigned int min_vecs, unsigned int max_vecs,
                                   unsigned int flags, struct irq_affinity *affd)
{
    (void)affd;
    if (pci_dev_msi_enabled(pdev) || min_vecs < 1 || min_vecs > max_vecs)
        return -EINVAL;
    int msix_count = min3((int)max_vecs, linux_compatibility_pci_msix_table_size(linux_compatibility_pci_device_index(pdev)),
                          LINUX_COMPATIBILITY_MESSAGE_VECTORS_MAXIMUM);
    if ((flags & PCI_IRQ_MSIX) && msix_count >= (int)min_vecs && message_vectors_enable(pdev, msix_count, true) > 0)
        return msix_count;
    if ((flags & PCI_IRQ_MSI) && min_vecs == 1 && pdev->msi_cap && message_vectors_enable(pdev, 1, false) > 0)
        return 1;
    if ((flags & PCI_IRQ_INTX) && min_vecs == 1 && pdev->irq)
        return 1;
    return -ENOSPC;
}

int pci_alloc_irq_vectors(struct pci_dev *pdev, unsigned int min_vecs, unsigned int max_vecs, unsigned int flags)
{
    return pci_alloc_irq_vectors_affinity(pdev, min_vecs, max_vecs, flags, NULL);
}

int pci_enable_msi(struct pci_dev *pdev)
{
    int count = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
    return count < 0 ? count : 0;
}

/* Entries must name table entries 0..n-1 in order, as every linked driver does; other layouts are refused. */
int pci_enable_msix_range(struct pci_dev *pdev, struct msix_entry *entries, int minvec, int maxvec)
{
    for (int entry_index = 0; entry_index < maxvec; entry_index++)
        if (entries[entry_index].entry != entry_index)
            return -EINVAL;
    int count = pci_alloc_irq_vectors(pdev, minvec, maxvec, PCI_IRQ_MSIX);
    for (int entry_index = 0; entry_index < count; entry_index++)
        entries[entry_index].vector = pci_irq_vector(pdev, entry_index);
    return count;
}

void pci_free_irq_vectors(struct pci_dev *pdev)
{
    if (!pci_dev_msi_enabled(pdev))
        return;
    int index = linux_compatibility_pci_device_index(pdev);
    linux_compatibility_pci_message_vectors_disable(index);
    pdev->msix_enabled = 0;
    pdev->msi_enabled = 0;
    pdev->irq = linux_compatibility_pci_intx_irq(index);
}

int pci_irq_vector(struct pci_dev *pdev, unsigned int nr)
{
    int index = linux_compatibility_pci_device_index(pdev);
    if (!pci_dev_msi_enabled(pdev))
        return nr == 0 ? (int)pdev->irq : -EINVAL;
    return (int)nr < linux_compatibility_pci_message_vector_count(index) ? (int)message_irq(index, (int)nr) : -EINVAL;
}

/* No vector has an affinity mask: Linux code runs on one CPU at a time. */
const struct cpumask *pci_irq_get_affinity(struct pci_dev *pdev, int vec)
{
    (void)pdev;
    (void)vec;
    return NULL;
}
