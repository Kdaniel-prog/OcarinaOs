/* kernel/hal/cpu/port_io.h — x86 I/O port access, shared by every driver. */
#pragma once
#include <stdint.h>

static inline void port_write8(uint16_t port, uint8_t value)   { __asm__ volatile("outb %0, %1" :: "a"(value), "Nd"(port)); }
static inline void port_write16(uint16_t port, uint16_t value) { __asm__ volatile("outw %0, %1" :: "a"(value), "Nd"(port)); }
static inline void port_write32(uint16_t port, uint32_t value) { __asm__ volatile("outl %0, %1" :: "a"(value), "Nd"(port)); }

static inline uint8_t port_read8(uint16_t port)   { uint8_t value;  __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port)); return value; }
static inline uint16_t port_read16(uint16_t port) { uint16_t value; __asm__ volatile("inw %1, %0" : "=a"(value) : "Nd"(port)); return value; }
static inline uint32_t port_read32(uint16_t port) { uint32_t value; __asm__ volatile("inl %1, %0" : "=a"(value) : "Nd"(port)); return value; }
