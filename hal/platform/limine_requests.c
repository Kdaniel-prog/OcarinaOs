#include <stddef.h>
#include "limine_requests.h"

/* Base revision 3: no lower-half identity map and an HHDM limited to RAM, modules and framebuffers (docs/security.md). */
__attribute__((used, section(".limine_requests")))
LIMINE_BASE_REVISION(3)

__attribute__((used, section(".limine_requests")))
struct limine_memmap_request limine_memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_hhdm_request limine_hhdm_request = {
    .id = LIMINE_HHDM_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_module_request limine_module_request = {
    .id = LIMINE_MODULE_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_framebuffer_request limine_fb_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_efi_system_table_request limine_efi_st_request = {
    .id = LIMINE_EFI_SYSTEM_TABLE_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_rsdp_request limine_rsdp_request = {
    .id = LIMINE_RSDP_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_kernel_file_request limine_kernel_file_request = {
    .id = LIMINE_KERNEL_FILE_REQUEST,
    .revision = 0,
    .response = NULL
};

__attribute__((used, section(".limine_requests")))
struct limine_smp_request limine_smp_request = {
    .id = LIMINE_SMP_REQUEST,
    .revision = 0,
    .response = NULL,
    .flags = 0
};

int kernel_command_line_equals(const char *expected) {
    struct limine_kernel_file_response *response = limine_kernel_file_request.response;
    const char *text = response && response->kernel_file ? response->kernel_file->cmdline : NULL;
    if (!text) return 0;
    for (; *text && *text == *expected; text++, expected++) {}
    return *text == *expected;
}
