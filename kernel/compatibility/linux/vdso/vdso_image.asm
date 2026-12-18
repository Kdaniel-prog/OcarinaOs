; kernel/compatibility/linux/vdso/vdso_image.asm — linux-vdso.so.1 inside the kernel image; see docs/kernel/linux-abi.md ("vDSO").
section .rodata
align 16
global vdso_image_start, vdso_image_end
vdso_image_start:
    incbin "kernel/compatibility/linux/vdso/vdso.so"
vdso_image_end:

section .note.GNU-stack noalloc noexec nowrite progbits
