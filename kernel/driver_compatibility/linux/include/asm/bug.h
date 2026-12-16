/* Replaces arch/x86/include/asm/bug.h: BUG() and WARN() call the shim instead of trapping on ud2 (see docs/drivers/linux-driver-compatibility.md). */
#ifndef _ASM_X86_BUG_H
#define _ASM_X86_BUG_H

#include <linux/compiler.h>

void __noreturn linux_compatibility_bug(const char *file, int line);

#define HAVE_ARCH_BUG
#define BUG() linux_compatibility_bug(__FILE__, __LINE__)

#include <asm-generic/bug.h>

#endif
