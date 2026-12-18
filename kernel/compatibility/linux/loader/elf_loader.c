#include "elf_loader.h"
#include "lib/crypto/random.h"
#include "elf.h"
#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define PROGRAM_HEADER_LIMIT   64
#define STACK_INITIAL_SIZE     (160ULL * 1024)
_Static_assert(ELF_STACK_STRING_LIMIT + LAYOUT_STACK_GAP_LIMIT <= STACK_INITIAL_SIZE / 2, "the strings must leave room for the pointers");
#define AUXV_ENTRY_COUNT       19
#define RANDOM_BYTES           16
#define CPUID_FEATURES_LEAF    1

#define AT_NULL     0
#define AT_PHDR     3
#define AT_PHENT    4
#define AT_PHNUM    5
#define AT_PAGESZ   6
#define AT_BASE     7
#define AT_FLAGS    8
#define AT_ENTRY    9
#define AT_UID      11
#define AT_EUID     12
#define AT_GID      13
#define AT_EGID     14
#define AT_PLATFORM 15
#define AT_HWCAP    16
#define AT_CLKTCK   17
#define AT_SECURE   23
#define AT_RANDOM   25
#define AT_EXECFN   31
#define AT_SYSINFO_EHDR 33
#define CLOCK_TICKS_PER_SECOND 100

static uint64_t page_down(uint64_t value) { return value & ~(USER_PAGE_SIZE - 1); }
static uint64_t page_up(uint64_t value)   { return (value + USER_PAGE_SIZE - 1) & ~(USER_PAGE_SIZE - 1); }

static uint32_t segment_protection(uint32_t flags) {
    uint32_t protection = 0;
    if (flags & PF_R) protection |= PROT_READ;
    if (flags & PF_W) protection |= PROT_WRITE;
    if (flags & PF_X) protection |= PROT_EXEC;
    return protection;
}

/* A segment whose first page is shared with the previous one: copy those bytes now and widen the protection. */
static int load_shared_first_page(address_space_t *space, vnode_t *file, const elf64_phdr_t *header,
                                  uint64_t address, uint64_t page_end) {
    uint64_t copy_end = address + header->p_filesz < page_end ? address + header->p_filesz : page_end;
    uint8_t buffer[256];
    uint32_t protection = address_space_find(space, page_down(address))->protection | segment_protection(header->p_flags);
    int result = address_space_protect(space, page_down(address), USER_PAGE_SIZE, protection | PROT_WRITE);   /* the write obeys it */
    for (uint64_t position = address; result == 0 && position < copy_end; position += sizeof(buffer)) {
        uint64_t chunk = copy_end - position < sizeof(buffer) ? copy_end - position : sizeof(buffer);
        if (vfs_read(file, buffer, header->p_offset + (position - address), chunk) != (int64_t)chunk) return -EIO;
        if (address_space_write(space, position, buffer, chunk) < 0) return -EFAULT;
    }
    return result < 0 ? result : address_space_protect(space, page_down(address), USER_PAGE_SIZE, protection);
}

static int load_segment(address_space_t *space, vnode_t *file, const elf64_phdr_t *header, uint64_t base) {
    uint64_t address   = base + header->p_vaddr;
    uint64_t start     = page_down(address);
    uint64_t file_end  = address + header->p_filesz;
    uint64_t memory_end = page_up(address + header->p_memsz);
    uint64_t file_offset = header->p_offset - (address - start);
    if ((header->p_offset & (USER_PAGE_SIZE - 1)) != (address & (USER_PAGE_SIZE - 1))) return -ENOEXEC;
    if (address_space_find(space, start)) {
        int result = load_shared_first_page(space, file, header, address, start + USER_PAGE_SIZE);
        if (result < 0) return result;
        file_offset += USER_PAGE_SIZE;
        start += USER_PAGE_SIZE;
        if (start >= memory_end) return 0;
    }
    region_request_t request = {
        .address = start, .fixed = 1, .protection = segment_protection(header->p_flags),
        .kind = REGION_FILE_PRIVATE, .vnode = file, .file_offset = file_offset,
    };
    uint64_t file_page_end = page_up(file_end);
    if (file_end > start) {
        request.length     = file_page_end - start;
        request.file_bytes = file_end - start;
        int64_t result = address_space_map(space, &request);
        if (result < 0) return (int)result;
    } else {
        file_page_end = start;
    }
    if (memory_end > file_page_end) {
        request.address = file_page_end;
        request.length  = memory_end - file_page_end;
        request.kind    = REGION_ANONYMOUS;
        request.vnode   = NULL;
        int64_t result = address_space_map(space, &request);
        if (result < 0) return (int)result;
    }
    return 0;
}

int elf_load(address_space_t *space, vnode_t *file, uint64_t dynamic_base, elf_image_t *out) {
    elf64_ehdr_t header;
    if (vfs_read(file, &header, 0, sizeof(header)) != (int64_t)sizeof(header)) return -ENOEXEC;
    if (header.e_ident[0] != ELFMAG0 || header.e_ident[1] != ELFMAG1 || header.e_ident[2] != ELFMAG2 ||
        header.e_ident[3] != ELFMAG3 || header.e_ident[4] != ELFCLASS64 || header.e_machine != EM_X86_64 ||
        (header.e_type != ET_EXEC && header.e_type != ET_DYN) ||
        header.e_phentsize != sizeof(elf64_phdr_t) || header.e_phnum == 0 || header.e_phnum > PROGRAM_HEADER_LIMIT)
        return -ENOEXEC;

    uint64_t table_size = (uint64_t)header.e_phnum * sizeof(elf64_phdr_t);
    elf64_phdr_t *headers = kmalloc(table_size);
    if (!headers) return -ENOMEM;
    int result = 0;
    if (vfs_read(file, headers, header.e_phoff, table_size) != (int64_t)table_size) { result = -ENOEXEC; goto done; }

    uint64_t base = header.e_type == ET_DYN ? dynamic_base : 0;
    memory_set(out, 0, sizeof(*out));
    out->load_base = base;
    out->entry = base + header.e_entry;
    out->program_header_count = header.e_phnum;
    for (int index = 0; index < header.e_phnum && result == 0; index++) {
        const elf64_phdr_t *segment = &headers[index];
        if (segment->p_type == PT_INTERP) {
            uint64_t length = segment->p_filesz < ELF_INTERPRETER_PATH_MAX - 1 ? segment->p_filesz : ELF_INTERPRETER_PATH_MAX - 1;
            if (vfs_read(file, out->interpreter, segment->p_offset, length) != (int64_t)length) result = -ENOEXEC;
            out->interpreter[length] = '\0';
        } else if (segment->p_type == PT_PHDR) {
            out->program_headers_address = base + segment->p_vaddr;
        } else if (segment->p_type == PT_LOAD && segment->p_memsz) {
            result = load_segment(space, file, segment, base);
            uint64_t end = page_up(base + segment->p_vaddr + segment->p_memsz);
            if (end > out->image_end) out->image_end = end;
            if (!out->program_headers_address && header.e_phoff >= segment->p_offset &&
                header.e_phoff < segment->p_offset + segment->p_filesz)
                out->program_headers_address = base + segment->p_vaddr + (header.e_phoff - segment->p_offset);
        }
    }
done:
    kfree(headers);
    return result;
}

static int count_strings(const char *const *strings, uint64_t *total_bytes) {
    int count = 0;
    while (strings && strings[count]) {
        if (count >= ELF_ARGUMENT_COUNT_LIMIT) return -E2BIG;
        *total_bytes += string_length(strings[count]) + 1;
        count++;
    }
    return count;
}

static uint64_t cpu_feature_bits(void) {
    uint32_t eax = CPUID_FEATURES_LEAF, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    return edx;
}

int64_t elf_build_stack(address_space_t *space, const elf_stack_request_t *stack_request) {
    const char *const *argv = stack_request->argv, *const *envp = stack_request->envp;
    const elf_image_t *main_image = stack_request->main_image;
    const char *executable_path = stack_request->executable_path;
    region_request_t request = {
        .address = space->layout.stack_top - STACK_INITIAL_SIZE, .length = STACK_INITIAL_SIZE, .fixed = 1,
        .protection = PROT_READ | PROT_WRITE, .kind = REGION_ANONYMOUS, .grows_down = 1,
    };
    int64_t mapped = address_space_map(space, &request);
    if (mapped < 0) return mapped;

    static const char platform[] = "x86_64";
    uint64_t string_bytes = string_length(executable_path) + 1 + sizeof(platform);
    int argument_count = count_strings(argv, &string_bytes);
    int environment_count = count_strings(envp, &string_bytes);
    if (argument_count < 0 || environment_count < 0 || string_bytes > ELF_STACK_STRING_LIMIT) return -E2BIG;

    uint64_t cursor = space->layout.stack_top - space->layout.stack_gap - sizeof(uint64_t) - string_bytes;
    uint64_t strings_start = cursor;
    uint64_t execfn_address = cursor;
    if (address_space_write(space, cursor, executable_path, string_length(executable_path) + 1) < 0) return -EFAULT;
    cursor += string_length(executable_path) + 1;
    uint64_t platform_address = cursor;
    if (address_space_write(space, cursor, platform, sizeof(platform)) < 0) return -EFAULT;
    cursor += sizeof(platform);
    uint64_t argument_strings = cursor;
    space->argument_start = cursor;
    for (int index = 0; index < argument_count; index++) {
        uint64_t length = string_length(argv[index]) + 1;
        if (address_space_write(space, cursor, argv[index], length) < 0) return -EFAULT;
        cursor += length;
    }
    uint64_t environment_strings = cursor;
    space->argument_end = space->environment_start = cursor;
    for (int index = 0; index < environment_count; index++) {
        uint64_t length = string_length(envp[index]) + 1;
        if (address_space_write(space, cursor, envp[index], length) < 0) return -EFAULT;
        cursor += length;
    }
    space->environment_end = cursor;

    uint64_t random_address = (strings_start - RANDOM_BYTES) & ~15ULL;
    uint8_t random[RANDOM_BYTES];
    random_bytes(random, sizeof(random));   /* glibc's stack canary and pointer guard */
    if (address_space_write(space, random_address, random, sizeof(random)) < 0) return -EFAULT;

    uint64_t word_count = 1 + (uint64_t)argument_count + 1 + (uint64_t)environment_count + 1 + AUXV_ENTRY_COUNT * 2;
    uint64_t stack_pointer = (random_address - word_count * sizeof(uint64_t)) & ~15ULL;
    uint64_t *words = kmalloc(word_count * sizeof(uint64_t));
    if (!words) return -ENOMEM;
    uint64_t position = 0;
    words[position++] = (uint64_t)argument_count;
    for (int index = 0; index < argument_count; index++) {
        words[position++] = argument_strings;
        argument_strings += string_length(argv[index]) + 1;
    }
    words[position++] = 0;
    for (int index = 0; index < environment_count; index++) {
        words[position++] = environment_strings;
        environment_strings += string_length(envp[index]) + 1;
    }
    words[position++] = 0;
    const uint64_t auxiliary[AUXV_ENTRY_COUNT * 2] = {
        AT_PHDR,   main_image->program_headers_address,
        AT_PHENT,  sizeof(elf64_phdr_t),
        AT_PHNUM,  main_image->program_header_count,
        AT_PAGESZ, USER_PAGE_SIZE,
        AT_BASE,   stack_request->interpreter_base,
        AT_FLAGS,  0,
        AT_ENTRY,  main_image->entry,
        AT_UID,    stack_request->uid,
        AT_EUID,   stack_request->euid,
        AT_GID,    stack_request->gid,
        AT_EGID,   stack_request->egid,
        AT_PLATFORM, platform_address,
        AT_HWCAP,  cpu_feature_bits(),
        AT_CLKTCK, CLOCK_TICKS_PER_SECOND,
        AT_SECURE, (uint64_t)stack_request->secure,
        AT_RANDOM, random_address,
        AT_EXECFN, execfn_address,
        AT_SYSINFO_EHDR, stack_request->vdso_image,
        AT_NULL,   0,
    };
    memory_copy(&words[position], auxiliary, sizeof(auxiliary));
    int result = address_space_write(space, stack_pointer, words, word_count * sizeof(uint64_t));
    kfree(words);
    return result < 0 ? result : (int64_t)stack_pointer;
}
