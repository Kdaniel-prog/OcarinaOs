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
extern struct limine_kernel_file_request      limine_kernel_file_request;

#define KERNEL_COMMAND_LINE_FAULTS_SELF_TEST "ocarina.self_test=faults"   /* drivers inject one recoverable fault each */

/* The self-test ISOs set the whole command line to one word, such as "ocarina.self_test=stack". */
int kernel_command_line_equals(const char *expected);
