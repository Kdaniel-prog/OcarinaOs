#pragma once
#include <stdint.h>
#include "compatibility/linux/memory/address_space.h"
/* ELF64 loading into an address space and the initial process stack (argc, argv, envp, auxv). */

#define ELF_INTERPRETER_PATH_MAX 256
#define ELF_STACK_STRING_LIMIT   (64ULL * 1024)   /* argv + envp + path strings on the initial stack; more is E2BIG */
#define ELF_ARGUMENT_COUNT_LIMIT 4096             /* strings per argv or envp array; more is E2BIG */

typedef struct elf_image {
    uint64_t entry;
    uint64_t load_base;
    uint64_t program_headers_address;   /* AT_PHDR */
    uint16_t program_header_count;
    uint64_t image_end;                 /* end of the highest segment, the initial program break */
    char     interpreter[ELF_INTERPRETER_PATH_MAX];
} elf_image_t;

/* Maps the PT_LOAD segments of file; ET_DYN images are placed at dynamic_base. Returns 0 or a negative errno. */
int elf_load(address_space_t *space, vnode_t *file, uint64_t dynamic_base, elf_image_t *out);

/* What the startup stack carries: arguments, environment and the auxiliary vector values. */
typedef struct elf_stack_request {
    const char *const *argv;
    const char *const *envp;
    const elf_image_t *main_image;
    uint64_t           interpreter_base;
    uint64_t           vdso_image;         /* AT_SYSINFO_EHDR, 0 without a vDSO */
    const char        *executable_path;
    uint32_t           uid, euid, gid, egid;
    int                secure;             /* AT_SECURE: the exec changed IDs or raised capabilities */
} elf_stack_request_t;

/* Builds the startup stack at USER_STACK_TOP and returns the initial RSP, or a negative errno. */
int64_t elf_build_stack(address_space_t *space, const elf_stack_request_t *stack_request);
