#pragma once
#include "limine.h"

extern uint64_t                               limine_base_revision[3];
extern struct limine_memmap_request           limine_memmap_request;
extern struct limine_hhdm_request             limine_hhdm_request;
extern struct limine_module_request           limine_module_request;
extern struct limine_framebuffer_request      limine_fb_request;
extern struct limine_efi_system_table_request limine_efi_st_request;
extern struct limine_rsdp_request             limine_rsdp_request;
extern struct limine_smp_request              limine_smp_request;
extern struct limine_kernel_file_request      limine_kernel_file_request;   /* its cmdline is the kernel command line */
