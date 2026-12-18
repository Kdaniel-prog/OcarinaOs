/* kernel/compatibility/linux/vdso/vdso.lds — layout of linux-vdso.so.1 (after Linux arch/x86/entry/vdso/vdso-layout.lds.S); see docs/kernel/linux-abi.md ("vDSO"). */
SECTIONS
{
    PROVIDE_HIDDEN(vdso_data = . - 4096);
    . = SIZEOF_HEADERS;

    .hash           : { *(.hash) }                  :text
    .gnu.hash       : { *(.gnu.hash) }
    .dynsym         : { *(.dynsym) }
    .dynstr         : { *(.dynstr) }
    .gnu.version    : { *(.gnu.version) }
    .gnu.version_d  : { *(.gnu.version_d) }
    .gnu.version_r  : { *(.gnu.version_r) }
    .dynamic        : { *(.dynamic) }               :text :dynamic
    .rodata         : { *(.rodata*) }               :text
    .text           : { *(.text*) }                 :text

    /DISCARD/       : { *(.data*) *(.bss*) *(.got*) *(.plt*) *(.eh_frame*) *(.comment) *(.note*) }
}

PHDRS
{
    text    PT_LOAD    FLAGS(5) FILEHDR PHDRS;
    dynamic PT_DYNAMIC FLAGS(4);
}

VERSION
{
    LINUX_2.6 {
    global:
        clock_gettime;
        __vdso_clock_gettime;
        gettimeofday;
        __vdso_gettimeofday;
        time;
        __vdso_time;
        getcpu;
        __vdso_getcpu;
    local: *;
    };
}
