/* linux/io.h — ioremap and the ioread/iowrite family, which accept MMIO addresses and port-I/O cookies. */
#pragma once
#include <linux/types.h>
#include <linux/compiler_types.h>
#include <linux/string.h>
#include <asm/io.h>

struct device;

/* Port-I/O cookies live below this address, MMIO mappings far above it (the scheme of Linux lib/iomap.c). */
#define PIO_OFFSET    0x10000UL
#define PIO_MASK      0x0ffffUL
#define PIO_RESERVED  0x40000UL

void __iomem *ioremap(resource_size_t physical_address, unsigned long size);
void iounmap(volatile void __iomem *address);
void __iomem *devm_ioremap(struct device *dev, resource_size_t physical_address, resource_size_t size);

#define ioremap_wc(address, size)    ioremap(address, size)
#define ioremap_uc(address, size)    ioremap(address, size)
#define ioremap_cache(address, size) ioremap(address, size)
#define devm_ioremap_wc(dev, address, size) devm_ioremap(dev, address, size)

static inline void __iomem *ioport_map(unsigned long port, unsigned int count)
{
    (void)count;
    return (void __iomem *)(PIO_OFFSET + (port & PIO_MASK));
}

static inline void ioport_unmap(void __iomem *address)
{
    (void)address;
}

#define __linux_compatibility_is_port(address) ((unsigned long)(address) < PIO_RESERVED)
#define __linux_compatibility_port(address)    ((u16)((unsigned long)(address) & PIO_MASK))

static inline unsigned int ioread8(const void __iomem *address)
{
    return __linux_compatibility_is_port(address) ? inb(__linux_compatibility_port(address)) : readb(address);
}

static inline unsigned int ioread16(const void __iomem *address)
{
    return __linux_compatibility_is_port(address) ? inw(__linux_compatibility_port(address)) : readw(address);
}

static inline unsigned int ioread32(const void __iomem *address)
{
    return __linux_compatibility_is_port(address) ? inl(__linux_compatibility_port(address)) : readl(address);
}

static inline void iowrite8(u8 value, void __iomem *address)
{
    if (__linux_compatibility_is_port(address)) outb(value, __linux_compatibility_port(address));
    else writeb(value, address);
}

static inline void iowrite16(u16 value, void __iomem *address)
{
    if (__linux_compatibility_is_port(address)) outw(value, __linux_compatibility_port(address));
    else writew(value, address);
}

static inline void iowrite32(u32 value, void __iomem *address)
{
    if (__linux_compatibility_is_port(address)) outl(value, __linux_compatibility_port(address));
    else writel(value, address);
}
