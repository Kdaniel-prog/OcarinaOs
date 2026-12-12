/* asm/io.h — x86 port I/O and MMIO accessors. */
#pragma once
#include <linux/types.h>
#include <linux/compiler_types.h>
#include <asm/page.h>

static inline u8 inb(u16 port) { u8 value; __asm__ __volatile__("inb %1, %0" : "=a"(value) : "Nd"(port)); return value; }
static inline u16 inw(u16 port) { u16 value; __asm__ __volatile__("inw %1, %0" : "=a"(value) : "Nd"(port)); return value; }
static inline u32 inl(u16 port) { u32 value; __asm__ __volatile__("inl %1, %0" : "=a"(value) : "Nd"(port)); return value; }
static inline void outb(u8 value, u16 port) { __asm__ __volatile__("outb %0, %1" : : "a"(value), "Nd"(port)); }
static inline void outw(u16 value, u16 port) { __asm__ __volatile__("outw %0, %1" : : "a"(value), "Nd"(port)); }
static inline void outl(u32 value, u16 port) { __asm__ __volatile__("outl %0, %1" : : "a"(value), "Nd"(port)); }

static inline u8 readb(const volatile void __iomem *address) { return *(const volatile u8 *)address; }
static inline u16 readw(const volatile void __iomem *address) { return *(const volatile u16 *)address; }
static inline u32 readl(const volatile void __iomem *address) { return *(const volatile u32 *)address; }
static inline u64 readq(const volatile void __iomem *address) { return *(const volatile u64 *)address; }
static inline void writeb(u8 value, volatile void __iomem *address) { *(volatile u8 *)address = value; }
static inline void writew(u16 value, volatile void __iomem *address) { *(volatile u16 *)address = value; }
static inline void writel(u32 value, volatile void __iomem *address) { *(volatile u32 *)address = value; }
static inline void writeq(u64 value, volatile void __iomem *address) { *(volatile u64 *)address = value; }

#define readb_relaxed(address)         readb(address)
#define readw_relaxed(address)         readw(address)
#define readl_relaxed(address)         readl(address)
#define readq_relaxed(address)         readq(address)
#define writeb_relaxed(value, address) writeb(value, address)
#define writew_relaxed(value, address) writew(value, address)
#define writel_relaxed(value, address) writel(value, address)
#define writeq_relaxed(value, address) writeq(value, address)
