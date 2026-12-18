#pragma once
#include <stdint.h>

/* ── Mach-O magic numbers ─────────────────────────────────────────── */
#define MH_MAGIC_64     0xFEEDFACFU   /* 64-bit little-endian         */
#define MH_CIGAM_64     0xCFFAEDFEU   /* 64-bit big-endian (swap)     */

/* ── File types (mach_header_64.filetype) ────────────────────────── */
#define MH_EXECUTE      0x2           /* demand-paged executable       */

/* ── CPU types ───────────────────────────────────────────────────── */
#define CPU_TYPE_X86_64     0x01000007
#define CPU_SUBTYPE_ALL     0x3

/* ── Load command types ──────────────────────────────────────────── */
#define LC_SEGMENT_64       0x19
#define LC_UNIXTHREAD       0x5
#define LC_MAIN             0x80000028  /* entry point (modern binaries) */

/* ── VM protection flags ─────────────────────────────────────────── */
#define VM_PROT_NONE    0x0
#define VM_PROT_READ    0x1
#define VM_PROT_WRITE   0x2
#define VM_PROT_EXECUTE 0x4

/* ── Structures ──────────────────────────────────────────────────── */

typedef struct {
    uint32_t    magic;
    int32_t     cputype;
    int32_t     cpusubtype;
    uint32_t    filetype;
    uint32_t    ncmds;
    uint32_t    sizeofcmds;
    uint32_t    flags;
    uint32_t    reserved;
} __attribute__((packed)) mach_header_64_t;

typedef struct {
    uint32_t    cmd;
    uint32_t    cmdsize;
} __attribute__((packed)) load_command_t;

typedef struct {
    uint32_t    cmd;            /* LC_SEGMENT_64 */
    uint32_t    cmdsize;
    char        segname[16];
    uint64_t    vmaddr;
    uint64_t    vmsize;
    uint64_t    fileoff;
    uint64_t    filesize;
    int32_t     maxprot;
    int32_t     initprot;
    uint32_t    nsects;
    uint32_t    flags;
} __attribute__((packed)) segment_command_64_t;

typedef struct {
    uint32_t    cmd;            /* LC_UNIXTHREAD */
    uint32_t    cmdsize;
    uint32_t    flavor;         /* x86_THREAD_STATE64 = 4 */
    uint32_t    count;
    /* x86_thread_state64 follows: rax rbx rcx rdx rdi rsi rbp rsp
       r8  r9  r10 r11 r12 r13 r14 r15 rip rflags cs fs gs         */
    uint64_t    rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp;
    uint64_t    r8,  r9,  r10, r11, r12, r13, r14, r15;
    uint64_t    rip, rflags, cs, fs, gs;
} __attribute__((packed)) thread_command_t;

typedef struct {
    uint32_t    cmd;            /* LC_MAIN */
    uint32_t    cmdsize;
    uint64_t    entryoff;       /* file offset of main() */
    uint64_t    stacksize;      /* initial stack size (0 = default)  */
} __attribute__((packed)) entry_point_command_t;
