/* kernel/driver_compatibility/linux/runtime/processor.c — the x86 CPU description Linux code reads (boot_cpu_data) and its kernel FPU sections. */
#include <asm/processor.h>
#include <asm/cpufeature.h>
#include <asm/cpuid/api.h>
#include <asm/fpu/api.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define CPUID_PROCESSOR_INFORMATION 1
#define CLFLUSH_LINE_SHIFT          8      /* CPUID.1:EBX[15:8]: the CLFLUSH line in 8-byte units */
#define CLFLUSH_LINE_MASK           0xff
#define CLFLUSH_LINE_UNIT           8

struct cpuinfo_x86 boot_cpu_data;

/* arch/x86/lib/cpu.c x86_family: family 15 adds the extended family field. */
static u8 processor_family(u32 signature)
{
    u8 family = (signature >> 8) & 0xf;
    return family == 0xf ? family + ((signature >> 20) & 0xff) : family;
}

/* Only features whose Linux code needs no FPU state: the kernel runs without SSE, so SSE paths must stay off. */
void linux_compatibility_processor_initialize(void)
{
    u32 eax, ebx, ecx, edx;
    cpuid(CPUID_PROCESSOR_INFORMATION, &eax, &ebx, &ecx, &edx);
    boot_cpu_data.x86 = processor_family(eax);   // ttm_prot_from_caching maps uncached only on family > 3
    if (edx & BIT(X86_FEATURE_CLFLUSH % 32))
        set_cpu_cap(&boot_cpu_data, X86_FEATURE_CLFLUSH);
    boot_cpu_data.x86_clflush_size = ((ebx >> CLFLUSH_LINE_SHIFT) & CLFLUSH_LINE_MASK) * CLFLUSH_LINE_UNIT;
    boot_cpu_data.x86_cache_alignment = boot_cpu_data.x86_clflush_size;
}

/* Unreachable while no SSE feature is reported: callers check the feature first (drm_memcpy_from_wc). */
void kernel_fpu_begin_mask(unsigned int mask)
{
    (void)mask;
    linux_compatibility_panic("Linux code used the FPU, which the kernel does not save");
}

void kernel_fpu_end(void)
{
    linux_compatibility_panic("Linux code used the FPU, which the kernel does not save");
}
