/* OcarinaOs Kernel Linker Script – Limine kompatibilis */
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(kmain)

PHDRS {
    limine_requests PT_LOAD FLAGS(4);  /* R */
    text            PT_LOAD FLAGS(5);  /* R+X */
    rodata          PT_LOAD FLAGS(4);  /* R */
    data            PT_LOAD FLAGS(6);  /* R+W */
}

SECTIONS {
    . = 0xFFFFFFFF80000000;  /* higher-half kernel (-2GB)*/

    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests

    . = ALIGN(0x1000);

    .text : {
        *(.text .text.*)
    } :text

    . = ALIGN(0x1000);

    .rodata : {
        *(.rodata .rodata.*)
    } :rodata

    . = ALIGN(0x1000);

    /* Written once at boot: exception_table_initialize sorts it (kernel/hal/cpu/interrupts/exception_table.c). */
    .exception_table : {
        exception_table_start = .;
        KEEP(*(.exception_table))
        exception_table_end = .;
    } :data

    .data : {
        *(.data .data.*)
    } :data

    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    /DISCARD/ : {
        *(.eh_frame)
        *(.note .note.*)
    }
}
