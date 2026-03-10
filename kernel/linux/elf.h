#pragma once
#include <stdint.h>

// ELF64 type definitions (freestanding – no system headers required)

// ── ELF identification ────────────────────────────────────────────────────────
#define ELFMAG0       0x7F
#define ELFMAG1       'E'
#define ELFMAG2       'L'
#define ELFMAG3       'F'
#define ELFCLASS64    2     // 64-bit ELF
#define ELFDATA2LSB   1     // little-endian
#define ET_EXEC       2     // executable file
#define ET_DYN        3     // shared object / PIE
#define EM_X86_64     62    // AMD x86-64 architecture

// ── Program header types ──────────────────────────────────────────────────────
#define PT_NULL       0
#define PT_LOAD       1
#define PT_DYNAMIC    2
#define PT_INTERP     3
#define PT_NOTE       4
#define PT_PHDR       6
#define PT_TLS        7

// ── Program header flags ──────────────────────────────────────────────────────
#define PF_X          0x1   // execute
#define PF_W          0x2   // write
#define PF_R          0x4   // read

// ── ELF64 file header ─────────────────────────────────────────────────────────
typedef struct __attribute__((packed)) {
    uint8_t  e_ident[16];   // magic + class + data + version + OS/ABI + padding
    uint16_t e_type;        // ET_EXEC or ET_DYN
    uint16_t e_machine;     // EM_X86_64
    uint32_t e_version;     // EV_CURRENT = 1
    uint64_t e_entry;       // virtual entry point
    uint64_t e_phoff;       // offset of program header table
    uint64_t e_shoff;       // offset of section header table
    uint32_t e_flags;
    uint16_t e_ehsize;      // sizeof(elf64_ehdr_t) = 64
    uint16_t e_phentsize;   // sizeof(elf64_phdr_t) = 56
    uint16_t e_phnum;       // number of program headers
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf64_ehdr_t;

// ── ELF64 program header ──────────────────────────────────────────────────────
typedef struct __attribute__((packed)) {
    uint32_t p_type;        // PT_LOAD, etc.
    uint32_t p_flags;       // PF_R | PF_W | PF_X
    uint64_t p_offset;      // offset in file
    uint64_t p_vaddr;       // virtual address in memory
    uint64_t p_paddr;       // physical address (ignored for user ELFs)
    uint64_t p_filesz;      // bytes in file image
    uint64_t p_memsz;       // bytes in memory image (>= p_filesz, rest zeroed)
    uint64_t p_align;       // alignment (power of 2)
} elf64_phdr_t;
